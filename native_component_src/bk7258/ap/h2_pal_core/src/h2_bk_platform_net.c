#include "h2_bk_platform_core.h"

/* lwIP exports POSIX-name macros; parse the complete PAL before them. */
#include "h2_bk_net_addr.h"
#include "h2_bk_net_result.h"
#include "h2_bk_netif_internal.h"
#include "h2_bk_net_rtp_trace.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

#include <components/netif.h>
#include <driver/aon_rtc.h>
#include <lwip/inet.h>
#include <lwip/inet_chksum.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <os/os.h>
#include "h2_bk_udp_receive.h"

#if defined(H2_BK_NET_TLS_CERT_TRACE)
#include "FreeRTOS.h"
#include "task.h"
#include <armstar.h>
#include <soc/soc.h>
#endif

#define H2_BK_NET_TLS_SOCKET_MAX 8u
#define H2_BK_NET_TLS_ALPN_MAX 2u
#define H2_BK_NET_TLS_ALPN_LEN 16u
#define H2_BK_NET_RESOLVER_MAX 8u

typedef enum bk_net_tls_socket_state {
  BK_NET_TLS_SOCKET_FREE = 0,
  BK_NET_TLS_SOCKET_ACTIVE,
  BK_NET_TLS_SOCKET_CONFIGURING,
  BK_NET_TLS_SOCKET_CLOSING,
} bk_net_tls_socket_state_t;

typedef struct bk_net_tls_socket {
  bk_net_tls_socket_state_t state;
  h2_pal_net_socket_t fd;
  mbedtls_ssl_context ssl;
  mbedtls_ssl_config config;
  mbedtls_x509_crt ca;
  char alpn_storage[H2_BK_NET_TLS_ALPN_MAX][H2_BK_NET_TLS_ALPN_LEN];
  const char* alpn[H2_BK_NET_TLS_ALPN_MAX + 1u];
  uint64_t random_ms, bio_ms;
  size_t random_calls, bio_calls;
#if defined(H2_BK_NET_TLS_CERT_TRACE)
  size_t sent_bytes, received_bytes;
  int last_recv_result, last_recv_errno;
#endif
} bk_net_tls_socket_t;

typedef struct bk_net_resolver {
  beken_mutex_t lock;
  beken_semaphore_t done;
  int completed;
  int closed;
  h2_pal_result_t result;
  h2_pal_net_addr_list_t addrs;
  h2_pal_net_family_t family;
  char host[];
} bk_net_resolver_t;

static bk_net_tls_socket_t s_bk_tls_sockets[H2_BK_NET_TLS_SOCKET_MAX];
static beken_mutex_t s_bk_tls_mutex;
static int s_bk_tls_mutex_ready;
static beken_mutex_t s_bk_tls_io_mutexes[H2_BK_NET_TLS_SOCKET_MAX];
static uint32_t s_bk_tls_generations[H2_BK_NET_TLS_SOCKET_MAX];
static size_t s_bk_resolver_count;

static int wait_fd(int fd, int write_ready, uint32_t timeout_ms);
static uint64_t bk_net_now_ms(void);
static uint32_t bk_net_timeout_remaining_ms(uint64_t deadline_ms);

#if defined(H2_BK_NET_RTP_TRACE)
static h2_bk_net_rtp_trace_event_t* s_rtp_trace_records;
static size_t s_rtp_trace_capacity;
static h2_bk_net_rtp_trace_stats_t s_rtp_trace_stats;
#endif

h2_pal_result_t h2_bk_net_rtp_trace_start(h2_bk_net_rtp_trace_event_t* records,
                                          size_t capacity) {
  if (records == NULL || capacity == 0u) return H2_PAL_ERR_INVALID_ARG;
#if defined(H2_BK_NET_RTP_TRACE)
  uint32_t critical = rtos_enter_critical();
  if (s_rtp_trace_records != NULL) {
    rtos_exit_critical(critical);
    return H2_PAL_ERR_BUSY;
  }
  memset(&s_rtp_trace_stats, 0, sizeof(s_rtp_trace_stats));
  s_rtp_trace_capacity = capacity;
  s_rtp_trace_records = records;
  rtos_exit_critical(critical);
  return H2_PAL_OK;
#else
  return H2_PAL_ERR_UNSUPPORTED;
#endif
}

h2_pal_result_t h2_bk_net_rtp_trace_stop(
    h2_bk_net_rtp_trace_stats_t* out_stats) {
  if (out_stats == NULL) return H2_PAL_ERR_INVALID_ARG;
  memset(out_stats, 0, sizeof(*out_stats));
#if defined(H2_BK_NET_RTP_TRACE)
  uint32_t critical = rtos_enter_critical();
  if (s_rtp_trace_records == NULL) {
    rtos_exit_critical(critical);
    return H2_PAL_ERR_INVALID_STATE;
  }
  *out_stats = s_rtp_trace_stats;
  s_rtp_trace_records = NULL;
  s_rtp_trace_capacity = 0u;
  rtos_exit_critical(critical);
  return H2_PAL_OK;
#else
  return H2_PAL_ERR_UNSUPPORTED;
#endif
}

#if defined(H2_BK_NET_RTP_TRACE)
static uint32_t bk_net_trace_u32(const uint8_t* value) {
  return (uint32_t)value[0] << 24u | (uint32_t)value[1] << 16u |
         (uint32_t)value[2] << 8u | value[3];
}

static void bk_net_trace_datagram(uint8_t direction, int fd,
                                  const uint8_t* packet, size_t size,
                                  int result, int socket_errno,
                                  uint64_t started_us, uint64_t completed_us) {
  const int is_rtp = packet != NULL && size >= 12u && size <= UINT16_MAX &&
                     (packet[0] & 0xc0u) == 0x80u &&
                     !(packet[1] >= 192u && packet[1] <= 223u);
  const uint64_t elapsed_us =
      completed_us >= started_us ? completed_us - started_us : 0u;
  uint32_t critical = rtos_enter_critical();
  if (s_rtp_trace_records != NULL) {
    if (direction == H2_BK_RTP_TRACE_SEND) {
      ++s_rtp_trace_stats.send_calls;
      if (elapsed_us > s_rtp_trace_stats.max_send_us) {
        s_rtp_trace_stats.max_send_us = elapsed_us;
        s_rtp_trace_stats.max_send_started_us = started_us;
      }
    } else {
      ++s_rtp_trace_stats.receive_calls;
      if (elapsed_us > s_rtp_trace_stats.max_receive_us) {
        s_rtp_trace_stats.max_receive_us = elapsed_us;
        s_rtp_trace_stats.max_receive_started_us = started_us;
      }
    }
    if (is_rtp) {
      if (s_rtp_trace_stats.count < s_rtp_trace_capacity) {
        s_rtp_trace_records[s_rtp_trace_stats.count++] =
            (h2_bk_net_rtp_trace_event_t){
                .started_us = started_us,
                .completed_us = completed_us,
                .ssrc = bk_net_trace_u32(packet + 8u),
                .rtp_timestamp = bk_net_trace_u32(packet + 4u),
                .fd = fd,
                .result = result,
                .socket_errno = socket_errno,
                .sequence = (uint16_t)((uint16_t)packet[2] << 8u | packet[3]),
                .packet_bytes = (uint16_t)size,
                .direction = direction,
                .payload_type = packet[1] & 0x7fu};
      } else {
        ++s_rtp_trace_stats.overflow;
      }
    }
  }
  rtos_exit_critical(critical);
}
#endif

static void bk_net_tls_init(void) {
  if (!s_bk_tls_mutex_ready && rtos_init_mutex(&s_bk_tls_mutex) == kNoErr) {
    size_t index = 0u;
    for (; index < H2_BK_NET_TLS_SOCKET_MAX; ++index) {
      s_bk_tls_sockets[index].fd = -1;
      if (rtos_init_mutex(&s_bk_tls_io_mutexes[index]) != kNoErr) {
        break;
      }
    }
    if (index == H2_BK_NET_TLS_SOCKET_MAX) {
      s_bk_tls_mutex_ready = 1;
    } else {
      while (index > 0u) {
        index -= 1u;
        (void)rtos_deinit_mutex(&s_bk_tls_io_mutexes[index]);
      }
      (void)rtos_deinit_mutex(&s_bk_tls_mutex);
    }
  }
}

static int bk_net_tls_find(h2_pal_net_socket_t fd) {
  for (size_t index = 0u; index < H2_BK_NET_TLS_SOCKET_MAX; ++index) {
    if (s_bk_tls_sockets[index].state != BK_NET_TLS_SOCKET_FREE &&
        s_bk_tls_sockets[index].fd == fd) {
      return (int)index;
    }
  }
  return -1;
}

static int bk_net_tls_find_free(void) {
  for (size_t index = 0u; index < H2_BK_NET_TLS_SOCKET_MAX; ++index) {
    if (s_bk_tls_sockets[index].state == BK_NET_TLS_SOCKET_FREE) {
      return (int)index;
    }
  }
  return -1;
}

static int bk_net_tls_take_mutex(beken_mutex_t* mutex, int bounded,
                                 uint32_t timeout_ms, uint64_t deadline_ms) {
  if (mutex == NULL || *mutex == NULL) {
    return H2_PAL_ERR_UNAVAILABLE;
  }
  if (!bounded) {
    return rtos_lock_mutex(mutex) == kNoErr ? H2_PAL_OK
                                            : H2_PAL_ERR_UNAVAILABLE;
  }
  uint32_t remaining_ms =
      timeout_ms == 0u ? 0u : bk_net_timeout_remaining_ms(deadline_ms);
  if (timeout_ms != 0u && remaining_ms == 0u) {
    return H2_PAL_ERR_TIMEOUT;
  }
  bk_err_t result = remaining_ms == 0u
                        ? rtos_trylock_mutex(mutex)
                        : rtos_lock_mutex_timeout(mutex, remaining_ms);
  if (result == kNoErr) {
    return H2_PAL_OK;
  }
  return timeout_ms == 0u ? H2_PAL_ERR_WOULD_BLOCK : H2_PAL_ERR_TIMEOUT;
}

static int bk_net_tls_acquire(h2_pal_net_socket_t fd, int bounded,
                              uint32_t timeout_ms, uint64_t deadline_ms,
                              bk_net_tls_socket_t** out_socket,
                              size_t* out_index) {
  if (!s_bk_tls_mutex_ready) {
    return 0;
  }
  int rc =
      bk_net_tls_take_mutex(&s_bk_tls_mutex, bounded, timeout_ms, deadline_ms);
  if (rc != H2_PAL_OK) {
    return rc;
  }
  int slot_index = bk_net_tls_find(fd);
  if (slot_index < 0) {
    (void)rtos_unlock_mutex(&s_bk_tls_mutex);
    return 0;
  }
  bk_net_tls_socket_t* slot = &s_bk_tls_sockets[slot_index];
  if (slot->state != BK_NET_TLS_SOCKET_ACTIVE) {
    (void)rtos_unlock_mutex(&s_bk_tls_mutex);
    return H2_PAL_ERR_CLOSED;
  }
  uint32_t generation = s_bk_tls_generations[slot_index];
  (void)rtos_unlock_mutex(&s_bk_tls_mutex);

  rc = bk_net_tls_take_mutex(&s_bk_tls_io_mutexes[slot_index], bounded,
                             timeout_ms, deadline_ms);
  if (rc != H2_PAL_OK) {
    return rc;
  }
  rc = bk_net_tls_take_mutex(&s_bk_tls_mutex, bounded, timeout_ms, deadline_ms);
  if (rc != H2_PAL_OK) {
    (void)rtos_unlock_mutex(&s_bk_tls_io_mutexes[slot_index]);
    return rc;
  }
  if (slot->state != BK_NET_TLS_SOCKET_ACTIVE || slot->fd != fd ||
      s_bk_tls_generations[slot_index] != generation) {
    (void)rtos_unlock_mutex(&s_bk_tls_mutex);
    (void)rtos_unlock_mutex(&s_bk_tls_io_mutexes[slot_index]);
    return H2_PAL_ERR_CLOSED;
  }
  (void)rtos_unlock_mutex(&s_bk_tls_mutex);
  *out_socket = slot;
  *out_index = (size_t)slot_index;
  return 1;
}

static void bk_net_tls_release(size_t slot_index) {
  (void)rtos_unlock_mutex(&s_bk_tls_io_mutexes[slot_index]);
}

static int bk_net_tls_random(void* user, unsigned char* out, size_t len) {
  bk_net_tls_socket_t* socket = user;
  uint64_t started = bk_net_now_ms();
  int rc = h2_pal_crypto_random(h2_bk_platform_crypto_api(), out, len);
  uint64_t completed = bk_net_now_ms();
  if (socket != NULL) {
    ++socket->random_calls;
    if (completed >= started) socket->random_ms += completed - started;
  }
  if (completed >= started && completed - started >= 1000u) {
    char message[160];
    (void)snprintf(message, sizeof(message),
                   "stage=tls_random bytes=%zu elapsed_ms=%llu rc=%d", len,
                   (unsigned long long)(completed - started), rc);
    (void)h2_pal_log_write(h2_bk_platform_log_api(), H2_PAL_LOG_WARN, "pal/net",
                           message);
  }
  return rc == H2_PAL_OK ? 0 : -1;
}

static void bk_net_tls_trace_io(bk_net_tls_socket_t* socket, const char* stage,
                                uint64_t started, size_t bytes, int result,
                                int socket_error) {
  uint64_t completed = bk_net_now_ms();
  ++socket->bio_calls;
  if (completed >= started) socket->bio_ms += completed - started;
  if (completed < started || completed - started < 1000u) return;
  char message[192];
  (void)snprintf(message, sizeof(message),
                 "stage=%s bytes=%zu elapsed_ms=%llu result=%d socket_errno=%d",
                 stage, bytes, (unsigned long long)(completed - started),
                 result, socket_error);
  (void)h2_pal_log_write(h2_bk_platform_log_api(), H2_PAL_LOG_WARN, "pal/net",
                         message);
}

static int bk_net_tls_send_raw(void* user, const unsigned char* data,
                               size_t len) {
  bk_net_tls_socket_t* socket = (bk_net_tls_socket_t*)user;
  uint64_t started = bk_net_now_ms();
  int sent = send(socket->fd, data, len, MSG_DONTWAIT);
  int socket_error = sent < 0 ? errno : 0;
#if defined(H2_BK_NET_TLS_CERT_TRACE)
  if (sent > 0) socket->sent_bytes += (size_t)sent;
#endif
  bk_net_tls_trace_io(socket, "tls_bio_send", started, len, sent, socket_error);
  if (sent >= 0) {
    return sent;
  }
  return socket_error == EAGAIN || socket_error == EWOULDBLOCK ||
                 socket_error == EINTR
             ? MBEDTLS_ERR_SSL_WANT_WRITE
             : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static int bk_net_tls_recv_raw(void* user, unsigned char* data, size_t len) {
  bk_net_tls_socket_t* socket = (bk_net_tls_socket_t*)user;
  uint64_t started = bk_net_now_ms();
  int received = recv(socket->fd, data, len, MSG_DONTWAIT);
  int socket_error = received < 0 ? errno : 0;
#if defined(H2_BK_NET_TLS_CERT_TRACE)
  if (received > 0) socket->received_bytes += (size_t)received;
  socket->last_recv_result = received;
  socket->last_recv_errno = socket_error;
#endif
  bk_net_tls_trace_io(socket, "tls_bio_recv", started, len, received,
                      socket_error);
  if (received >= 0) {
    return received;
  }
  return socket_error == EAGAIN || socket_error == EWOULDBLOCK ||
                 socket_error == EINTR
             ? MBEDTLS_ERR_SSL_WANT_READ
             : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static void bk_net_tls_free(bk_net_tls_socket_t* socket) {
  if (socket == NULL || socket->state == BK_NET_TLS_SOCKET_FREE) {
    return;
  }
  mbedtls_ssl_free(&socket->ssl);
  mbedtls_ssl_config_free(&socket->config);
  mbedtls_x509_crt_free(&socket->ca);
  memset(socket, 0, sizeof(*socket));
  socket->fd = -1;
}

static int bk_net_tls_wait(bk_net_tls_socket_t* socket, int result,
                           uint32_t timeout_ms) {
  if (result == MBEDTLS_ERR_SSL_WANT_READ) {
    return wait_fd(socket->fd, 0, timeout_ms);
  }
  if (result == MBEDTLS_ERR_SSL_WANT_WRITE) {
    return wait_fd(socket->fd, 1, timeout_ms);
  }
  return H2_PAL_ERR_IO;
}

static h2_pal_result_t bk_net_tls_copy_alpn(
    bk_net_tls_socket_t* socket, const h2_pal_net_tls_config_t* config) {
  if (config->alpn == NULL || config->alpn[0] == '\0') {
    return H2_PAL_OK;
  }
  if (strlen(config->alpn) >= H2_BK_NET_TLS_ALPN_LEN) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  (void)strcpy(socket->alpn_storage[0], config->alpn);
  socket->alpn[0] = socket->alpn_storage[0];
  return H2_PAL_OK;
}

#if defined(H2_BK_NET_TLS_CERT_TRACE)
static void bk_net_tls_trace_handshake(bk_net_tls_socket_t* socket,
                                       const char* phase, size_t step,
                                       uint32_t budget_ms, uint64_t elapsed_ms,
                                       int result) {
  /* FIONREAD observes queued bytes without consuming data or clearing SO_ERROR.
   * A failed query is explicit; it is never treated as an empty receive queue.
   */
  int queued = 0;
  int query_result = ioctl(socket->fd, FIONREAD, &queued);
  if (query_result != 0) queued = -1;
  char message[384];
  (void)snprintf(
      message, sizeof(message),
      "stage=tls_handshake_io phase=%s thread=%p fd=%d step=%zu state=%d "
      "in_left=%zu out_left=%zu queued=%d query_rc=%d tx_bytes=%zu rx_bytes=%zu "
      "recv_result=%d recv_errno=%d budget_ms=%u elapsed_ms=%llu rc=%d",
      phase, (void*)xTaskGetCurrentTaskHandle(), socket->fd, step,
      socket->ssl.MBEDTLS_PRIVATE(state), socket->ssl.MBEDTLS_PRIVATE(in_left),
      socket->ssl.MBEDTLS_PRIVATE(out_left), queued, query_result,
      socket->sent_bytes, socket->received_bytes, socket->last_recv_result,
      socket->last_recv_errno, (unsigned)budget_ms,
      (unsigned long long)elapsed_ms, result);
  (void)h2_pal_log_write(h2_bk_platform_log_api(), H2_PAL_LOG_WARN, "pal/net",
                         message);
}

/* Qualification-only wrappers observe the real SDK operations. No certificate,
 * hash, signature, key bytes or application credentials enter the trace. */
static size_t bk_net_cert_count(const mbedtls_x509_crt* chain) {
  size_t count = 0u;
  for (; chain != NULL; chain = chain->next) {
    if (chain->raw.len != 0u) ++count;
  }
  return count;
}

typedef struct bk_net_cert_sample {
  uint64_t started_ms;
  uint32_t cpu_ticks;
  uint32_t all_ticks;
  uint32_t reg8;
} bk_net_cert_sample_t;

static bk_net_cert_sample_t bk_net_cert_begin(void) {
  /* Flush the currently running slice into FreeRTOS' existing counter. No
   * priority, affinity or frequency change is made by this diagnostic. */
  rtos_delay_milliseconds(1u);
  TaskStatus_t task;
  vTaskGetInfo(NULL, &task, pdFALSE, eInvalid);
  return (bk_net_cert_sample_t){.started_ms = bk_net_now_ms(),
                                .cpu_ticks = task.ulRunTimeCounter,
                                .all_ticks = portGET_RUN_TIME_COUNTER_VALUE(),
                                .reg8 = REG_READ(SOC_SYS_REG_BASE + 0x8u * 4u)};
}

static void bk_net_cert_trace(const char* operation,
                              const bk_net_cert_sample_t* sample, size_t bytes,
                              size_t count, const mbedtls_pk_context* key,
                              int result) {
  uint64_t completed = bk_net_now_ms();
  uint32_t all_ticks = portGET_RUN_TIME_COUNTER_VALUE();
  uint32_t reg8 = REG_READ(SOC_SYS_REG_BASE + 0x8u * 4u);
  rtos_delay_milliseconds(1u);
  TaskStatus_t task;
  vTaskGetInfo(NULL, &task, pdFALSE, eInvalid);
  char message[384];
  (void)snprintf(
      message, sizeof(message),
      "stage=tls_certificate op=%s thread=%p name=%s elapsed_ms=%llu "
      "cpu_ticks=%u total_ticks=%u reg8_start=0x%x reg8_end=0x%x "
      "bytes=%zu count=%zu key=%s bits=%zu key_context=%p rc=%d",
      operation, (void*)xTaskGetCurrentTaskHandle(), task.pcTaskName,
      (unsigned long long)(completed - sample->started_ms),
      (unsigned)(task.ulRunTimeCounter - sample->cpu_ticks),
      (unsigned)(all_ticks - sample->all_ticks), (unsigned)sample->reg8,
      (unsigned)reg8, bytes, count,
      key == NULL ? "none" : mbedtls_pk_get_name(key),
      key == NULL ? 0u : mbedtls_pk_get_bitlen(key),
      key == NULL ? NULL : key->MBEDTLS_PRIVATE(pk_ctx), result);
  (void)h2_pal_log_write(h2_bk_platform_log_api(), H2_PAL_LOG_WARN, "pal/net",
                         message);
}

static void bk_net_cert_trace_hardware(void) {
  /* Decode the same read-only selectors as the SDK's bk_pm_cpu_freq_dump().
   * This is register readback, not a PM vote or an oscillator measurement. */
  uint32_t critical = rtos_enter_critical();
  uint32_t reg8 = REG_READ(SOC_SYS_REG_BASE + 0x8u * 4u);
  uint32_t reg4 = REG_READ(SOC_SYS_REG_BASE + 0x4u * 4u);
  uint32_t reg5 = REG_READ(SOC_SYS_REG_BASE + 0x5u * 4u);
  uint32_t ccr = SCB->CCR;
  uint32_t mpu = MPU->CTRL;
  rtos_exit_critical(critical);
  uint32_t source = (reg8 >> 4u) & 3u;
  uint32_t source_hz = source == 3u   ? 480000000u
                       : source == 2u ? 320000000u
                                      : 0u;
  uint32_t divider = (reg8 & 15u) + 1u;
  uint32_t cpu0_hz = source_hz / divider / ((reg4 & 16u) != 0u ? 1u : 2u);
  uint32_t cpu1_hz = source_hz / divider / ((reg5 & 16u) != 0u ? 1u : 2u);
  char message[256];
  (void)snprintf(message, sizeof(message),
                 "stage=tls_hardware thread=%p reg8=0x%x reg4=0x%x reg5=0x%x "
                 "cpu0_hz=%u cpu1_hz=%u ccr=0x%x mpu=0x%x stack=%p",
                 (void*)xTaskGetCurrentTaskHandle(), (unsigned)reg8,
                 (unsigned)reg4, (unsigned)reg5, (unsigned)cpu0_hz,
                 (unsigned)cpu1_hz, (unsigned)ccr, (unsigned)mpu,
                 (void*)&critical);
  (void)h2_pal_log_write(h2_bk_platform_log_api(), H2_PAL_LOG_INFO, "pal/net",
                         message);
}

extern int __real_mbedtls_x509_crt_parse(mbedtls_x509_crt*,
                                         const unsigned char*, size_t);
int __wrap_mbedtls_x509_crt_parse(mbedtls_x509_crt* chain,
                                  const unsigned char* data, size_t bytes) {
  bk_net_cert_sample_t sample = bk_net_cert_begin();
  int rc = __real_mbedtls_x509_crt_parse(chain, data, bytes);
  bk_net_cert_trace("parse_pem", &sample, bytes, bk_net_cert_count(chain),
                    &chain->pk, rc);
  return rc;
}

extern int __real_mbedtls_x509_crt_parse_der_nocopy(mbedtls_x509_crt*,
                                                    const unsigned char*,
                                                    size_t);
int __wrap_mbedtls_x509_crt_parse_der_nocopy(mbedtls_x509_crt* chain,
                                             const unsigned char* data,
                                             size_t bytes) {
  bk_net_cert_sample_t sample = bk_net_cert_begin();
  int rc = __real_mbedtls_x509_crt_parse_der_nocopy(chain, data, bytes);
  bk_net_cert_trace("parse_der", &sample, bytes, bk_net_cert_count(chain),
                    &chain->pk, rc);
  return rc;
}

extern int __real_mbedtls_pk_verify_ext(mbedtls_pk_type_t, const void*,
                                        mbedtls_pk_context*, mbedtls_md_type_t,
                                        const unsigned char*, size_t,
                                        const unsigned char*, size_t);
int __wrap_mbedtls_pk_verify_ext(mbedtls_pk_type_t type, const void* options,
                                 mbedtls_pk_context* key, mbedtls_md_type_t md,
                                 const unsigned char* hash, size_t hash_bytes,
                                 const unsigned char* signature,
                                 size_t signature_bytes) {
  bk_net_cert_sample_t sample = bk_net_cert_begin();
  int rc = __real_mbedtls_pk_verify_ext(type, options, key, md, hash,
                                        hash_bytes, signature, signature_bytes);
  bk_net_cert_trace("verify_signature", &sample, signature_bytes, 1u, key, rc);
  return rc;
}

extern int __real_mbedtls_x509_crt_verify_restartable(
    mbedtls_x509_crt*, mbedtls_x509_crt*, mbedtls_x509_crl*,
    const mbedtls_x509_crt_profile*, const char*, uint32_t*,
    int (*)(void*, mbedtls_x509_crt*, int, uint32_t*), void*,
    mbedtls_x509_crt_restart_ctx*);
int __wrap_mbedtls_x509_crt_verify_restartable(
    mbedtls_x509_crt* chain, mbedtls_x509_crt* trusted, mbedtls_x509_crl* crl,
    const mbedtls_x509_crt_profile* profile, const char* hostname,
    uint32_t* flags, int (*verify)(void*, mbedtls_x509_crt*, int, uint32_t*),
    void* user, mbedtls_x509_crt_restart_ctx* restart) {
  bk_net_cert_trace_hardware();
  bk_net_cert_sample_t sample = bk_net_cert_begin();
  int rc = __real_mbedtls_x509_crt_verify_restartable(
      chain, trusted, crl, profile, hostname, flags, verify, user, restart);
  bk_net_cert_trace("verify_chain", &sample, 0u, bk_net_cert_count(chain),
                    &chain->pk, rc);
  return rc;
}
#endif

static h2_pal_result_t bk_net_tls_load_ca(
    bk_net_tls_socket_t* socket, const h2_pal_net_tls_config_t* config) {
  if (config->verify == H2_PAL_NET_TLS_VERIFY_INSECURE_TEST_ONLY) {
    mbedtls_ssl_conf_authmode(&socket->config, MBEDTLS_SSL_VERIFY_NONE);
    return H2_PAL_OK;
  }
  mbedtls_ssl_conf_authmode(&socket->config, MBEDTLS_SSL_VERIFY_REQUIRED);
  if (config->root_ca_pem == NULL || config->root_ca_pem_len == 0u) {
    return H2_PAL_ERR_UNAVAILABLE;
  }
  if (config->root_ca_pem_len == SIZE_MAX) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  uint8_t* pem = h2_pal_mem_alloc(h2_bk_platform_default_allocator(),
                                  config->root_ca_pem_len + 1u);
  if (pem == NULL) {
    return H2_PAL_ERR_NO_MEMORY;
  }
  memcpy(pem, config->root_ca_pem, config->root_ca_pem_len);
  pem[config->root_ca_pem_len] = '\0';
  int result =
      mbedtls_x509_crt_parse(&socket->ca, pem, config->root_ca_pem_len + 1u);
  h2_pal_mem_free(h2_bk_platform_default_allocator(), pem);
  if (result != 0) {
    return H2_PAL_ERR_FORMAT;
  }
  mbedtls_ssl_conf_ca_chain(&socket->config, &socket->ca, NULL);
  return H2_PAL_OK;
}

/* Some SDK mbedTLS builds omit MBEDTLS_HAVE_TIME_DATE, which otherwise
 * accepts expired certificates even with VERIFY_REQUIRED. Compare the peer
 * chain against calibrated PAL wall time on every verified handshake. */
/* Certificate retention and built-in date checks are optional in board SDKs.
 * Verify calibrated validity while the peer chain is still available during
 * the handshake; never accept an expired or future peer because those SDK
 * options were disabled to save RAM. */
static int bk_net_tls_verify_dates(void* user, mbedtls_x509_crt* cert,
                                   int depth, uint32_t* flags) {
  (void)user;
  (void)depth;
  uint64_t wall_ms = 0u;
  if (h2_pal_time_get_wall_ms(h2_bk_platform_time_api(), &wall_ms) !=
      H2_PAL_OK) {
    *flags |= MBEDTLS_X509_BADCERT_OTHER;
    (void)h2_pal_log_write(h2_bk_platform_log_api(), H2_PAL_LOG_ERROR,
                           "pal/net", "tls_cert_time clock_unavailable");
    return 0;
  }
  time_t seconds = (time_t)(wall_ms / 1000u);
  struct tm utc;
  if (seconds < 0 || (uint64_t)seconds != wall_ms / 1000u ||
      gmtime_r(&seconds, &utc) == NULL) {
    *flags |= MBEDTLS_X509_BADCERT_OTHER;
    (void)h2_pal_log_write(h2_bk_platform_log_api(), H2_PAL_LOG_ERROR,
                           "pal/net", "tls_cert_time clock_unavailable");
    return 0;
  }
  mbedtls_x509_time now = {
      .year = utc.tm_year + 1900,
      .mon = utc.tm_mon + 1,
      .day = utc.tm_mday,
      .hour = utc.tm_hour,
      .min = utc.tm_min,
      .sec = utc.tm_sec,
  };
  if (mbedtls_x509_time_cmp(&cert->valid_from, &now) > 0) {
    *flags |= MBEDTLS_X509_BADCERT_FUTURE;
  }
  if (mbedtls_x509_time_cmp(&cert->valid_to, &now) < 0) {
    *flags |= MBEDTLS_X509_BADCERT_EXPIRED;
  }
  if ((*flags & (MBEDTLS_X509_BADCERT_FUTURE | MBEDTLS_X509_BADCERT_EXPIRED)) !=
      0u) {
    char diagnostic[180];
    (void)snprintf(
        diagnostic, sizeof(diagnostic),
        "tls_cert_time from=%d-%02d-%02d to=%d-%02d-%02d now=%d-%02d-%02d flags=0x%x",
        cert->valid_from.year, cert->valid_from.mon, cert->valid_from.day,
        cert->valid_to.year, cert->valid_to.mon, cert->valid_to.day, now.year,
        now.mon, now.day, (unsigned)*flags);
    (void)h2_pal_log_write(h2_bk_platform_log_api(), H2_PAL_LOG_ERROR,
                           "pal/net", diagnostic);
  }
  return 0;
}

static h2_pal_result_t bk_net_tls_handshake(
    bk_net_tls_socket_t* socket, uint32_t timeout_ms,
    h2_pal_net_tls_verify_t verify_mode) {
  uint64_t deadline = bk_net_now_ms() + timeout_ms;
#if defined(H2_BK_NET_TLS_CERT_TRACE)
  size_t step = 0u;
#endif
  for (;;) {
#if defined(H2_BK_NET_TLS_CERT_TRACE)
    uint64_t started = bk_net_now_ms();
#endif
    int result = mbedtls_ssl_handshake(&socket->ssl);
#if defined(H2_BK_NET_TLS_CERT_TRACE)
    bk_net_tls_trace_handshake(socket, "handshake-return", step++, timeout_ms,
                               bk_net_now_ms() - started, result);
#endif
    if (result == 0) {
      if (verify_mode == H2_PAL_NET_TLS_VERIFY_INSECURE_TEST_ONLY) {
        return H2_PAL_OK;
      }
      if (mbedtls_ssl_get_verify_result(&socket->ssl) != 0u) {
        return H2_PAL_ERR_TLS_VERIFY;
      }
      return H2_PAL_OK;
    }
    if (result != MBEDTLS_ERR_SSL_WANT_READ &&
        result != MBEDTLS_ERR_SSL_WANT_WRITE) {
      return result == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED
                 ? H2_PAL_ERR_TLS_VERIFY
                 : H2_PAL_ERR_IO;
    }
    uint32_t remaining = bk_net_timeout_remaining_ms(deadline);
    if (remaining == 0u) {
      return H2_PAL_ERR_TIMEOUT;
    }
    int wait_result = bk_net_tls_wait(socket, result, remaining);
    if (wait_result != H2_PAL_OK && wait_result != H2_PAL_ERR_WOULD_BLOCK) {
      return wait_result;
    }
  }
}

static void set_recv_timeout(int fd, uint32_t timeout_ms) {
  struct timeval timeout;
  timeout.tv_sec = (long)(timeout_ms / 1000u);
  timeout.tv_usec = (long)((timeout_ms % 1000u) * 1000u);
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
}

static int wait_fd(int fd, int write_ready, uint32_t timeout_ms) {
  fd_set fds;
  FD_ZERO(&fds);
  FD_SET(fd, &fds);
  struct timeval tv;
  tv.tv_sec = (long)(timeout_ms / 1000u);
  tv.tv_usec = (long)((timeout_ms % 1000u) * 1000u);
  int rc = select(fd + 1, write_ready ? NULL : &fds, write_ready ? &fds : NULL,
                  NULL, &tv);
  if (rc == 0) {
    return H2_PAL_ERR_TIMEOUT;
  }
  if (rc < 0) {
    return errno == EINTR ? H2_PAL_ERR_WOULD_BLOCK : H2_PAL_ERR_IO;
  }
  return H2_PAL_OK;
}

static int bk_net_socket_error(void) {
  return errno == EPIPE || errno == ECONNRESET || errno == ENOTCONN
             ? H2_PAL_ERR_CLOSED
             : H2_PAL_ERR_IO;
}

static uint64_t bk_net_now_ms(void) {
  /* The linked libc gettimeofday is an ENOSYS stub on this SDK. */
  return bk_aon_rtc_get_us() / 1000u;
}

static uint32_t bk_net_timeout_remaining_ms(uint64_t deadline_ms) {
  uint64_t now_ms = bk_net_now_ms();
  return now_ms >= deadline_ms ? 0u : (uint32_t)(deadline_ms - now_ms);
}

static int bk_net_resolve_addr(void* user, const char* host,
                               h2_pal_net_addr_t* out_addr) {
  if (out_addr == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  memset(out_addr, 0, sizeof(*out_addr));
  h2_pal_net_addr_list_t addrs;
  h2_pal_result_t result =
      h2_bk_net_resolve_all(user, host, H2_PAL_NET_FAMILY_ANY, &addrs);
  if (result == H2_PAL_OK) {
    *out_addr = h2_bk_net_first_addr(&addrs);
  }
  return result;
}

static h2_pal_result_t bk_net_resolver_reserve(void) {
  if (!s_bk_tls_mutex_ready || rtos_lock_mutex(&s_bk_tls_mutex) != kNoErr) {
    return H2_PAL_ERR_UNAVAILABLE;
  }
  h2_pal_result_t result = s_bk_resolver_count < H2_BK_NET_RESOLVER_MAX
                               ? H2_PAL_OK
                               : H2_PAL_ERR_NO_SPACE;
  if (result == H2_PAL_OK) {
    s_bk_resolver_count += 1u;
  }
  (void)rtos_unlock_mutex(&s_bk_tls_mutex);
  return result;
}

static void bk_net_resolver_release(void) {
  if (!s_bk_tls_mutex_ready || rtos_lock_mutex(&s_bk_tls_mutex) != kNoErr) {
    return;
  }
  if (s_bk_resolver_count > 0u) {
    s_bk_resolver_count -= 1u;
  }
  (void)rtos_unlock_mutex(&s_bk_tls_mutex);
}

static void bk_net_resolver_destroy(bk_net_resolver_t* resolver) {
  if (resolver == NULL) {
    return;
  }
  if (resolver->done != NULL) {
    (void)rtos_deinit_semaphore(&resolver->done);
  }
  if (resolver->lock != NULL) {
    (void)rtos_deinit_mutex(&resolver->lock);
  }
  h2_pal_mem_free(h2_bk_platform_default_allocator(), resolver);
  bk_net_resolver_release();
}

static void bk_net_resolver_worker(void* raw) {
  bk_net_resolver_t* resolver = (bk_net_resolver_t*)raw;
  h2_pal_net_addr_list_t addrs;
  h2_pal_result_t result =
      h2_bk_net_resolve_all(NULL, resolver->host, resolver->family, &addrs);
  (void)rtos_lock_mutex(&resolver->lock);
  resolver->result = result;
  if (result == H2_PAL_OK) {
    resolver->addrs = addrs;
  }
  resolver->completed = 1;
  int closed = resolver->closed;
  if (!closed) {
    (void)rtos_set_semaphore(&resolver->done);
  }
  (void)rtos_unlock_mutex(&resolver->lock);
  if (closed) {
    bk_net_resolver_destroy(resolver);
  }
  rtos_delete_thread(NULL);
}

static h2_pal_result_t bk_net_resolve_start_family(
    void* user, const char* host, h2_pal_net_family_t family,
    h2_pal_net_resolver_t** out_resolver) {
  (void)user;
  if (host == NULL || host[0] == '\0' || out_resolver == NULL ||
      (family != H2_PAL_NET_FAMILY_ANY && family != H2_PAL_NET_FAMILY_IPV4 &&
       family != H2_PAL_NET_FAMILY_IPV6)) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  *out_resolver = NULL;
#if !LWIP_IPV6
  if (family == H2_PAL_NET_FAMILY_IPV6) return H2_PAL_ERR_UNSUPPORTED;
#endif
  h2_pal_result_t reserve_result = bk_net_resolver_reserve();
  if (reserve_result != H2_PAL_OK) {
    return reserve_result;
  }
  size_t host_len = strlen(host);
  if (host_len >= SIZE_MAX - sizeof(bk_net_resolver_t)) {
    bk_net_resolver_release();
    return H2_PAL_ERR_NO_MEMORY;
  }
  bk_net_resolver_t* resolver = (bk_net_resolver_t*)h2_pal_mem_alloc(
      h2_bk_platform_default_allocator(), sizeof(*resolver) + host_len + 1u);
  if (resolver == NULL) {
    bk_net_resolver_release();
    return H2_PAL_ERR_NO_MEMORY;
  }
  memset(resolver, 0, sizeof(*resolver));
  resolver->family = family;
  memcpy(resolver->host, host, host_len + 1u);
  if (rtos_init_mutex(&resolver->lock) != kNoErr) {
    bk_net_resolver_destroy(resolver);
    return H2_PAL_ERR_NO_MEMORY;
  }
  if (rtos_init_semaphore(&resolver->done, 1) != kNoErr) {
    bk_net_resolver_destroy(resolver);
    return H2_PAL_ERR_NO_MEMORY;
  }
  if (rtos_create_thread(NULL, BEKEN_APPLICATION_PRIORITY, "h2_dns",
                         bk_net_resolver_worker, 4096u, resolver) != kNoErr) {
    bk_net_resolver_destroy(resolver);
    return H2_PAL_ERR_NO_MEMORY;
  }
  *out_resolver = (h2_pal_net_resolver_t*)resolver;
  return H2_PAL_OK;
}

static h2_pal_result_t bk_net_resolve_poll_all(
    void* user, h2_pal_net_resolver_t* resolver_handle,
    h2_pal_net_addr_list_t* out_addrs, uint32_t timeout_ms) {
  (void)user;
  bk_net_resolver_t* resolver = (bk_net_resolver_t*)resolver_handle;
  if (resolver == NULL || out_addrs == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  memset(out_addrs, 0, sizeof(*out_addrs));
  (void)rtos_lock_mutex(&resolver->lock);
  if (resolver->closed) {
    (void)rtos_unlock_mutex(&resolver->lock);
    return H2_PAL_ERR_INVALID_STATE;
  }
  if (resolver->completed) {
    h2_pal_result_t result = resolver->result;
    if (result == H2_PAL_OK) {
      *out_addrs = resolver->addrs;
    }
    (void)rtos_unlock_mutex(&resolver->lock);
    return result;
  }
  (void)rtos_unlock_mutex(&resolver->lock);

  bk_err_t wait_result = rtos_get_semaphore(&resolver->done, timeout_ms);
  (void)rtos_lock_mutex(&resolver->lock);
  if (!resolver->completed) {
    (void)rtos_unlock_mutex(&resolver->lock);
    return timeout_ms == 0u || wait_result == kNoErr ? H2_PAL_ERR_WOULD_BLOCK
                                                     : H2_PAL_ERR_TIMEOUT;
  }
  h2_pal_result_t result = resolver->result;
  if (result == H2_PAL_OK) {
    *out_addrs = resolver->addrs;
  }
  (void)rtos_unlock_mutex(&resolver->lock);
  return result;
}

static h2_pal_result_t bk_net_resolve_start(
    void* user, const char* host, h2_pal_net_resolver_t** out_resolver) {
  return bk_net_resolve_start_family(user, host, H2_PAL_NET_FAMILY_ANY,
                                     out_resolver);
}

static h2_pal_result_t bk_net_resolve_poll(void* user,
                                           h2_pal_net_resolver_t* resolver,
                                           h2_pal_net_addr_t* out_addr,
                                           uint32_t timeout_ms) {
  if (out_addr == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  memset(out_addr, 0, sizeof(*out_addr));
  h2_pal_net_addr_list_t addrs;
  h2_pal_result_t result =
      bk_net_resolve_poll_all(user, resolver, &addrs, timeout_ms);
  if (result == H2_PAL_OK) {
    *out_addr = h2_bk_net_first_addr(&addrs);
  }
  return result;
}

static void bk_net_resolve_close(void* user,
                                 h2_pal_net_resolver_t* resolver_handle) {
  (void)user;
  bk_net_resolver_t* resolver = (bk_net_resolver_t*)resolver_handle;
  if (resolver == NULL) {
    return;
  }
  (void)rtos_lock_mutex(&resolver->lock);
  resolver->closed = 1;
  int completed = resolver->completed;
  (void)rtos_unlock_mutex(&resolver->lock);
  if (completed) {
    bk_net_resolver_destroy(resolver);
  }
}

static int bk_net_get_host_addr_family(void* user, const char* prefix,
                                       h2_pal_net_family_t family,
                                       h2_pal_net_addr_t* out_addr) {
  (void)user;
  return h2_bk_netif_address_for_prefix(prefix, family, out_addr);
}

static int bk_net_get_host_addr(void* user, const char* prefix,
                                h2_pal_net_addr_t* out_addr) {
  int rc = bk_net_get_host_addr_family(user, prefix, H2_PAL_NET_FAMILY_IPV4,
                                       out_addr);
  return rc == H2_PAL_OK ? rc
                         : bk_net_get_host_addr_family(
                               user, prefix, H2_PAL_NET_FAMILY_IPV6, out_addr);
}

static int bk_net_open_socket(int family, int type) {
  int fd = socket(family, type, 0);
#if LWIP_IPV6
  if (fd >= 0 && family == AF_INET6) {
    int only = 1;
    if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &only, sizeof(only)) < 0) {
      closesocket(fd);
      return -1;
    }
  }
#endif
  return fd;
}

static int bk_net_bind_interface(int fd, const h2_pal_netif_ref_t* ref) {
  if (ref == NULL) return H2_PAL_ERR_INVALID_ARG;
  h2_pal_netif_status_t status = {0};
  int rc = h2_pal_netif_get_status(h2_bk_platform_netif_api(), ref, &status);
  if (rc != H2_PAL_OK) return rc;
  char name[H2_PAL_NETIF_NAME_MAX] = {0};
  rc = h2_bk_netif_native_name(status.ref.id, name, sizeof(name));
  if (rc != H2_PAL_OK) return rc;
  struct ifreq request = {0};
  if (strlen(name) >= sizeof(request.ifr_name)) return H2_PAL_ERR_INVALID_ARG;
  memcpy(request.ifr_name, name, strlen(name) + 1u);
  return setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, &request,
                    sizeof(request)) == 0
             ? H2_PAL_OK
             : H2_PAL_ERR_IO;
}

static int bk_net_udp_open(void* user, h2_pal_net_family_t family,
                           uint16_t port, h2_pal_net_socket_t* out_socket,
                           h2_pal_net_addr_t* out_bind_addr) {
  (void)user;
  if (out_socket == NULL || out_bind_addr == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  *out_socket = -1;
  if (family != H2_PAL_NET_FAMILY_IPV4 && family != H2_PAL_NET_FAMILY_IPV6) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  int lwip_family = h2_bk_net_family(family);
  if (lwip_family < 0) {
    return H2_PAL_ERR_UNSUPPORTED;
  }
  int fd = bk_net_open_socket(lwip_family, SOCK_DGRAM);
  if (fd < 0) {
    return H2_PAL_ERR_IO;
  }
  int reuse = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  set_recv_timeout(fd, 20u);

  h2_pal_net_addr_t bind_addr;
  memset(&bind_addr, 0, sizeof(bind_addr));
  bind_addr.family = family;
  bind_addr.port = port;
  struct sockaddr_storage storage;
  socklen_t sock_len = 0;
  int rc = h2_bk_net_to_sockaddr(&bind_addr, &storage, &sock_len);
  if (rc != H2_PAL_OK || bind(fd, (struct sockaddr*)&storage, sock_len) < 0) {
    closesocket(fd);
    return H2_PAL_ERR_IO;
  }
  if (getsockname(fd, (struct sockaddr*)&storage, &sock_len) < 0) {
    closesocket(fd);
    return H2_PAL_ERR_IO;
  }
  (void)h2_bk_net_from_sockaddr((const struct sockaddr*)&storage,
                                out_bind_addr);
  *out_socket = fd;
  return H2_PAL_OK;
}

static int bk_net_udp_open_bound(void* user, h2_pal_net_family_t family,
                                 uint16_t port,
                                 const h2_pal_net_bind_t* bind_config,
                                 h2_pal_net_socket_t* out_socket,
                                 h2_pal_net_addr_t* out_bind_addr) {
  if (out_socket == NULL || out_bind_addr == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  *out_socket = -1;
  memset(out_bind_addr, 0, sizeof(*out_bind_addr));
  if (family != H2_PAL_NET_FAMILY_IPV4 && family != H2_PAL_NET_FAMILY_IPV6) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  if (bind_config == NULL || bind_config->type == H2_PAL_NET_BIND_DEFAULT) {
    return bk_net_udp_open(user, family, port, out_socket, out_bind_addr);
  }
  if (bind_config->type == H2_PAL_NET_BIND_NETIF) {
    int rc = bk_net_udp_open(user, family, port, out_socket, out_bind_addr);
    if (rc == H2_PAL_OK)
      rc = bk_net_bind_interface(*out_socket, bind_config->netif);
    if (rc != H2_PAL_OK && *out_socket >= 0) {
      closesocket(*out_socket);
      *out_socket = -1;
      memset(out_bind_addr, 0, sizeof(*out_bind_addr));
    }
    return rc;
  }
  if (bind_config->type != H2_PAL_NET_BIND_SOURCE_ADDR) {
    return H2_PAL_ERR_UNSUPPORTED;
  }
  if (bind_config->source_addr.family != family) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  int native_family = h2_bk_net_family(family);
  if (native_family < 0) {
    return H2_PAL_ERR_UNSUPPORTED;
  }
  int fd = bk_net_open_socket(native_family, SOCK_DGRAM);
  if (fd < 0) {
    return H2_PAL_ERR_IO;
  }
  int reuse = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  h2_pal_net_addr_t source = bind_config->source_addr;
  source.port = port;
  struct sockaddr_storage storage;
  socklen_t size = 0;
  int rc = h2_bk_net_to_sockaddr(&source, &storage, &size);
  if (rc != H2_PAL_OK || bind(fd, (struct sockaddr*)&storage, size) < 0) {
    closesocket(fd);
    return rc == H2_PAL_OK ? H2_PAL_ERR_IO : rc;
  }
  if (getsockname(fd, (struct sockaddr*)&storage, &size) < 0) {
    closesocket(fd);
    return H2_PAL_ERR_IO;
  }
  rc = h2_bk_net_from_sockaddr((const struct sockaddr*)&storage, out_bind_addr);
  if (rc != H2_PAL_OK) {
    closesocket(fd);
    return rc;
  }
  *out_socket = fd;
  return H2_PAL_OK;
}

static int bk_net_udp_sendto(void* user, h2_pal_net_socket_t socket_fd,
                             const h2_pal_net_addr_t* addr, const uint8_t* data,
                             size_t len) {
  (void)user;
  if (socket_fd < 0 || addr == NULL || (data == NULL && len != 0u)) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  struct sockaddr_storage storage;
  socklen_t sock_len = 0;
  int rc = h2_bk_net_to_sockaddr(addr, &storage, &sock_len);
  if (rc != H2_PAL_OK) {
    return rc;
  }
#if defined(H2_BK_NET_RTP_TRACE)
  uint64_t started_us = bk_aon_rtc_get_us();
#endif
  int sent = sendto(socket_fd, data, (int)len, 0, (struct sockaddr*)&storage,
                    sock_len);
  int send_error = sent < 0 ? errno : 0;
  int result = h2_bk_net_udp_send_result(sent, send_error);
#if defined(H2_BK_NET_RTP_TRACE)
  bk_net_trace_datagram(H2_BK_RTP_TRACE_SEND, socket_fd, data, len, result,
                        send_error, started_us, bk_aon_rtc_get_us());
#endif
  if (sent < 0) {
    if (result == H2_PAL_ERR_WOULD_BLOCK) return result;
    char message[96];
    (void)snprintf(message, sizeof(message),
                   "UDP send failed fd=%d bytes=%zu errno=%d", socket_fd, len,
                   send_error);
    (void)h2_pal_log_write(h2_bk_platform_log_api(), H2_PAL_LOG_ERROR,
                           "pal/net", message);
    return result;
  }
  return sent;
}

static int bk_net_udp_recvfrom(void* user, h2_pal_net_socket_t socket_fd,
                               h2_pal_net_addr_t* out_addr, uint8_t* data,
                               size_t len, uint32_t timeout_ms) {
  (void)user;
  if (socket_fd < 0 || data == NULL || len == 0u) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  struct sockaddr_storage storage;
  socklen_t sock_len = sizeof(storage);
#if defined(H2_BK_NET_RTP_TRACE)
  uint64_t started_us = bk_aon_rtc_get_us();
#endif
  int got = h2_bk_udp_receive(socket_fd, data, len, (struct sockaddr*)&storage,
                              &sock_len, timeout_ms);
#if defined(H2_BK_NET_RTP_TRACE)
  bk_net_trace_datagram(H2_BK_RTP_TRACE_RECEIVE, socket_fd, data,
                        got > 0 ? (size_t)got : 0u, got, 0, started_us,
                        bk_aon_rtc_get_us());
#endif
  if (got < 0) {
    return got;
  }
  if (out_addr != NULL) {
    (void)h2_bk_net_from_sockaddr((const struct sockaddr*)&storage, out_addr);
  }
  return got;
}

static int bk_net_udp_join_multicast(void* user, h2_pal_net_socket_t socket_fd,
                                     const h2_pal_net_addr_t* addr) {
  (void)user;
  if (socket_fd < 0 || addr == NULL) {
    return H2_PAL_ERR_UNSUPPORTED;
  }
#if LWIP_IPV6
  if (addr->family == H2_PAL_NET_FAMILY_IPV6) {
    if (addr->ip[0] != 0xffu || addr->scope_id == 0u ||
        addr->scope_id > UINT8_MAX)
      return H2_PAL_ERR_INVALID_ARG;
    struct ipv6_mreq request = {0};
    memcpy(&request.ipv6mr_multiaddr, addr->ip, 16u);
    request.ipv6mr_interface = addr->scope_id;
    return setsockopt(socket_fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &request,
                      sizeof(request)) == 0
               ? H2_PAL_OK
               : H2_PAL_ERR_IO;
  }
#endif
  if (addr->family != H2_PAL_NET_FAMILY_IPV4) return H2_PAL_ERR_UNSUPPORTED;
  struct ip_mreq imreq;
  struct in_addr iaddr;
  memset(&imreq, 0, sizeof(imreq));
  memset(&iaddr, 0, sizeof(iaddr));
  memcpy(&imreq.imr_multiaddr, addr->ip, 4u);
  imreq.imr_interface.s_addr = INADDR_ANY;
  if (setsockopt(socket_fd, IPPROTO_IP, IP_MULTICAST_IF, &iaddr,
                 sizeof(iaddr)) < 0) {
    return H2_PAL_ERR_IO;
  }
  return setsockopt(socket_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &imreq,
                    sizeof(imreq)) == 0
             ? H2_PAL_OK
             : H2_PAL_ERR_IO;
}

static int bk_net_tcp_open(void* user, h2_pal_net_family_t family,
                           h2_pal_net_socket_t* out_socket) {
  (void)user;
  if (out_socket == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  *out_socket = -1;
  if (family != H2_PAL_NET_FAMILY_IPV4 && family != H2_PAL_NET_FAMILY_IPV6) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  int lwip_family = h2_bk_net_family(family);
  if (lwip_family < 0) {
    return H2_PAL_ERR_UNSUPPORTED;
  }
  int fd = bk_net_open_socket(lwip_family, SOCK_STREAM);
  if (fd < 0) {
    return H2_PAL_ERR_IO;
  }
  *out_socket = fd;
  return H2_PAL_OK;
}

static int bk_net_tcp_open_bound(void* user, h2_pal_net_family_t family,
                                 const h2_pal_net_bind_t* bind_config,
                                 h2_pal_net_socket_t* out_socket) {
  if (out_socket == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  *out_socket = -1;
  if (family != H2_PAL_NET_FAMILY_IPV4 && family != H2_PAL_NET_FAMILY_IPV6) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  if (bind_config == NULL || bind_config->type == H2_PAL_NET_BIND_DEFAULT) {
    return bk_net_tcp_open(user, family, out_socket);
  }
  if (bind_config->type == H2_PAL_NET_BIND_NETIF) {
    int rc = bk_net_tcp_open(user, family, out_socket);
    if (rc == H2_PAL_OK)
      rc = bk_net_bind_interface(*out_socket, bind_config->netif);
    if (rc != H2_PAL_OK && *out_socket >= 0) {
      closesocket(*out_socket);
      *out_socket = -1;
    }
    return rc;
  }
  if (bind_config->type != H2_PAL_NET_BIND_SOURCE_ADDR ||
      bind_config->source_addr.family != family) {
    return H2_PAL_ERR_UNSUPPORTED;
  }
  int result = bk_net_tcp_open(user, family, out_socket);
  if (result != H2_PAL_OK) {
    return result;
  }
  h2_pal_net_addr_t bind_addr = bind_config->source_addr;
  bind_addr.port = 0u;
  struct sockaddr_storage storage;
  socklen_t sock_len = 0;
  result = h2_bk_net_to_sockaddr(&bind_addr, &storage, &sock_len);
  if (result != H2_PAL_OK ||
      bind(*out_socket, (struct sockaddr*)&storage, sock_len) < 0) {
    closesocket(*out_socket);
    *out_socket = -1;
    return result == H2_PAL_OK ? H2_PAL_ERR_IO : result;
  }
  return H2_PAL_OK;
}

static h2_pal_result_t bk_net_tcp_connect(void* user,
                                          h2_pal_net_socket_t socket_fd,
                                          const h2_pal_net_addr_t* addr,
                                          uint32_t timeout_ms) {
  (void)user;
  if (socket_fd < 0 || addr == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  struct sockaddr_storage storage;
  socklen_t sock_len = 0;
  int rc = h2_bk_net_to_sockaddr(addr, &storage, &sock_len);
  if (rc != H2_PAL_OK) {
    return rc;
  }
  int flags = fcntl(socket_fd, F_GETFL, 0);
  if (flags < 0 || fcntl(socket_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
    return H2_PAL_ERR_IO;
  }
  if (connect(socket_fd, (struct sockaddr*)&storage, sock_len) == 0 ||
      errno == EISCONN) {
    (void)fcntl(socket_fd, F_SETFL, flags & ~O_NONBLOCK);
    return H2_PAL_OK;
  }
  if (errno != EINPROGRESS && errno != EALREADY && errno != EINTR) {
    (void)fcntl(socket_fd, F_SETFL, flags);
    return H2_PAL_ERR_IO;
  }
  rc = wait_fd(socket_fd, 1, timeout_ms);
  if (rc != H2_PAL_OK) {
    if (rc != H2_PAL_ERR_TIMEOUT && rc != H2_PAL_ERR_WOULD_BLOCK) {
      (void)fcntl(socket_fd, F_SETFL, flags);
    }
    return rc;
  }
  int so_error = 0;
  socklen_t so_error_len = sizeof(so_error);
  if (getsockopt(socket_fd, SOL_SOCKET, SO_ERROR, &so_error, &so_error_len) <
          0 ||
      so_error != 0) {
    (void)fcntl(socket_fd, F_SETFL, flags);
    return H2_PAL_ERR_IO;
  }
  return fcntl(socket_fd, F_SETFL, flags & ~O_NONBLOCK) == 0 ? H2_PAL_OK
                                                             : H2_PAL_ERR_IO;
}

static int bk_net_tcp_listen(void* user, h2_pal_net_family_t family,
                             uint16_t port,
                             const h2_pal_net_bind_t* bind_config,
                             h2_pal_net_socket_t* out_socket,
                             h2_pal_net_addr_t* out_bind_addr) {
  (void)user;
  if (out_socket == NULL || out_bind_addr == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  *out_socket = -1;
  h2_pal_net_addr_t bind_addr;
  memset(&bind_addr, 0, sizeof(bind_addr));
  bind_addr.family = family;
  if (bind_config != NULL && bind_config->type != H2_PAL_NET_BIND_DEFAULT) {
    if (bind_config->type != H2_PAL_NET_BIND_SOURCE_ADDR &&
        bind_config->type != H2_PAL_NET_BIND_NETIF) {
      return H2_PAL_ERR_UNSUPPORTED;
    }
    if (bind_config->type == H2_PAL_NET_BIND_SOURCE_ADDR &&
        bind_config->source_addr.family != family) {
      return H2_PAL_ERR_INVALID_ARG;
    }
    if (bind_config->type == H2_PAL_NET_BIND_SOURCE_ADDR)
      bind_addr = bind_config->source_addr;
  }
  bind_addr.port = port;
  int lwip_family = h2_bk_net_family(family);
  if (lwip_family < 0) {
    return H2_PAL_ERR_UNSUPPORTED;
  }
  int fd = bk_net_open_socket(lwip_family, SOCK_STREAM);
  if (fd < 0) {
    return H2_PAL_ERR_IO;
  }
  if (bind_config != NULL && bind_config->type == H2_PAL_NET_BIND_NETIF) {
    int rc = bk_net_bind_interface(fd, bind_config->netif);
    if (rc != H2_PAL_OK) {
      closesocket(fd);
      return rc;
    }
  }
  int reuse = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  struct sockaddr_storage storage;
  socklen_t sock_len = 0;
  int rc = h2_bk_net_to_sockaddr(&bind_addr, &storage, &sock_len);
  if (rc != H2_PAL_OK) {
    close(fd);
    return rc;
  }
  if (bind(fd, (struct sockaddr*)&storage, sock_len) < 0 || listen(fd, 4) < 0) {
    close(fd);
    return H2_PAL_ERR_IO;
  }
  if (getsockname(fd, (struct sockaddr*)&storage, &sock_len) < 0) {
    close(fd);
    return H2_PAL_ERR_IO;
  }
  (void)h2_bk_net_from_sockaddr((const struct sockaddr*)&storage,
                                out_bind_addr);
  *out_socket = fd;
  return H2_PAL_OK;
}

static h2_pal_result_t bk_net_tcp_accept(void* user,
                                         h2_pal_net_socket_t listen_fd,
                                         h2_pal_net_socket_t* out_socket,
                                         h2_pal_net_addr_t* out_peer_addr,
                                         uint32_t timeout_ms) {
  (void)user;
  if (listen_fd < 0 || out_socket == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  *out_socket = -1;
  int ready = wait_fd(listen_fd, 0, timeout_ms);
  if (ready != H2_PAL_OK) {
    return (h2_pal_result_t)ready;
  }
  struct sockaddr_storage storage;
  socklen_t sock_len = sizeof(storage);
  int fd = accept(listen_fd, (struct sockaddr*)&storage, &sock_len);
  if (fd < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
      return H2_PAL_ERR_WOULD_BLOCK;
    }
    return H2_PAL_ERR_IO;
  }
  if (out_peer_addr != NULL) {
    (void)h2_bk_net_from_sockaddr((const struct sockaddr*)&storage,
                                  out_peer_addr);
  }
  *out_socket = fd;
  return H2_PAL_OK;
}

static int bk_net_tcp_send(void* user, h2_pal_net_socket_t socket_fd,
                           const uint8_t* data, size_t len) {
  (void)user;
  if (socket_fd < 0 || (data == NULL && len != 0u)) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  if (len > (size_t)INT_MAX) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  bk_net_tls_socket_t* tls_socket = NULL;
  size_t tls_slot = 0u;
  int tls_result =
      bk_net_tls_acquire(socket_fd, 0, 0u, 0u, &tls_socket, &tls_slot);
  if (tls_result < 0) {
    return tls_result;
  }
  if (tls_result > 0) {
    int result = mbedtls_ssl_write(&tls_socket->ssl, data, len);
    bk_net_tls_release(tls_slot);
    if (result > 0) {
      return result;
    }
    if (result == MBEDTLS_ERR_SSL_WANT_READ ||
        result == MBEDTLS_ERR_SSL_WANT_WRITE) {
      return H2_PAL_ERR_WOULD_BLOCK;
    }
    return result == 0 ? H2_PAL_ERR_CLOSED : H2_PAL_ERR_IO;
  }
  int sent = send(socket_fd, data, (int)len, 0);
  if (sent == 0) {
    return H2_PAL_ERR_CLOSED;
  }
  return sent < 0 ? bk_net_socket_error() : sent;
}

static int bk_net_tcp_send_timeout(void* user, h2_pal_net_socket_t socket_fd,
                                   const uint8_t* data, size_t len,
                                   uint32_t timeout_ms) {
  (void)user;
  if (socket_fd < 0 || (data == NULL && len != 0u) || len > (size_t)INT_MAX) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  if (len == 0u) {
    return 0;
  }
  uint64_t deadline_ms = bk_net_now_ms() + timeout_ms;
  bk_net_tls_socket_t* tls_socket = NULL;
  size_t tls_slot = 0u;
  int tls_result = bk_net_tls_acquire(socket_fd, 1, timeout_ms, deadline_ms,
                                      &tls_socket, &tls_slot);
  if (tls_result < 0) {
    return tls_result;
  }
  if (tls_result > 0) {
    for (;;) {
      int result = mbedtls_ssl_write(&tls_socket->ssl, data, len);
      if (result > 0) {
        bk_net_tls_release(tls_slot);
        return result;
      }
      if (result != MBEDTLS_ERR_SSL_WANT_READ &&
          result != MBEDTLS_ERR_SSL_WANT_WRITE) {
        bk_net_tls_release(tls_slot);
        return result == 0 ? H2_PAL_ERR_CLOSED : H2_PAL_ERR_IO;
      }
      uint32_t remaining =
          timeout_ms == 0u ? 0u : bk_net_timeout_remaining_ms(deadline_ms);
      int wait_result = bk_net_tls_wait(tls_socket, result, remaining);
      if (wait_result == H2_PAL_ERR_TIMEOUT) {
        wait_result =
            timeout_ms == 0u ? H2_PAL_ERR_WOULD_BLOCK : H2_PAL_ERR_TIMEOUT;
      }
      if (wait_result != H2_PAL_OK && wait_result != H2_PAL_ERR_WOULD_BLOCK) {
        bk_net_tls_release(tls_slot);
        return wait_result;
      }
      if (wait_result == H2_PAL_ERR_WOULD_BLOCK && timeout_ms == 0u) {
        bk_net_tls_release(tls_slot);
        return H2_PAL_ERR_WOULD_BLOCK;
      }
    }
  }
  for (;;) {
    uint32_t remaining_ms =
        timeout_ms == 0u ? 0u : bk_net_timeout_remaining_ms(deadline_ms);
    int ready = wait_fd(socket_fd, 1, remaining_ms);
    if (ready != H2_PAL_OK) {
      if (ready == H2_PAL_ERR_TIMEOUT) {
        return timeout_ms == 0u ? H2_PAL_ERR_WOULD_BLOCK : H2_PAL_ERR_TIMEOUT;
      }
      if (ready == H2_PAL_ERR_WOULD_BLOCK && timeout_ms != 0u &&
          remaining_ms != 0u) {
        continue;
      }
      return ready;
    }
    int sent = send(socket_fd, data, (int)len, MSG_DONTWAIT);
    if (sent > 0) {
      return sent;
    }
    if (sent == 0) {
      return H2_PAL_ERR_CLOSED;
    }
    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
      return bk_net_socket_error();
    }
    if (timeout_ms == 0u) {
      return H2_PAL_ERR_WOULD_BLOCK;
    }
    if (bk_net_timeout_remaining_ms(deadline_ms) == 0u) {
      return H2_PAL_ERR_TIMEOUT;
    }
  }
}

static int bk_net_tcp_recv(void* user, h2_pal_net_socket_t socket_fd,
                           uint8_t* data, size_t len, uint32_t timeout_ms) {
  (void)user;
  if (socket_fd < 0 || data == NULL || len == 0u) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  uint64_t deadline_ms = bk_net_now_ms() + timeout_ms;
  bk_net_tls_socket_t* tls_socket = NULL;
  size_t tls_slot = 0u;
  int tls_result = bk_net_tls_acquire(socket_fd, 1, timeout_ms, deadline_ms,
                                      &tls_socket, &tls_slot);
  if (tls_result < 0) {
    return tls_result;
  }
  if (tls_result > 0) {
    for (;;) {
      int result = mbedtls_ssl_read(&tls_socket->ssl, data, len);
      if (result > 0) {
        bk_net_tls_release(tls_slot);
        return result;
      }
      if (result == 0 || result == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
        bk_net_tls_release(tls_slot);
        return H2_PAL_ERR_CLOSED;
      }
      if (result != MBEDTLS_ERR_SSL_WANT_READ &&
          result != MBEDTLS_ERR_SSL_WANT_WRITE) {
        bk_net_tls_release(tls_slot);
        return H2_PAL_ERR_IO;
      }
      uint32_t remaining =
          timeout_ms == 0u ? 0u : bk_net_timeout_remaining_ms(deadline_ms);
      int wait_result = bk_net_tls_wait(tls_socket, result, remaining);
      if (wait_result == H2_PAL_ERR_TIMEOUT) {
        wait_result =
            timeout_ms == 0u ? H2_PAL_ERR_WOULD_BLOCK : H2_PAL_ERR_TIMEOUT;
      }
      if (wait_result != H2_PAL_OK && wait_result != H2_PAL_ERR_WOULD_BLOCK) {
        bk_net_tls_release(tls_slot);
        return wait_result;
      }
      if (wait_result == H2_PAL_ERR_WOULD_BLOCK && timeout_ms == 0u) {
        bk_net_tls_release(tls_slot);
        return H2_PAL_ERR_WOULD_BLOCK;
      }
    }
  }
  /* SO_RCVTIMEO=0 means block forever on lwIP. Poll the plain socket
   * explicitly, then wait only within the caller's positive budget. */
  for (;;) {
    int got = recv(socket_fd, data, (int)len, MSG_DONTWAIT);
    if (got > 0) return got;
    if (got == 0) return H2_PAL_ERR_CLOSED;
    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
      return bk_net_socket_error();
    }
    if (timeout_ms == 0u) return H2_PAL_ERR_WOULD_BLOCK;
    uint32_t remaining = bk_net_timeout_remaining_ms(deadline_ms);
    if (remaining == 0u) return H2_PAL_ERR_TIMEOUT;
    int ready = wait_fd(socket_fd, 0, remaining);
    if (ready == H2_PAL_ERR_TIMEOUT) return H2_PAL_ERR_TIMEOUT;
    if (ready != H2_PAL_OK && ready != H2_PAL_ERR_WOULD_BLOCK) return ready;
  }
}

static void bk_net_close(void* user, h2_pal_net_socket_t socket_fd) {
  (void)user;
  if (socket_fd >= 0) {
    if (s_bk_tls_mutex_ready && rtos_lock_mutex(&s_bk_tls_mutex) == kNoErr) {
      int slot_index = bk_net_tls_find(socket_fd);
      if (slot_index >= 0) {
        bk_net_tls_socket_t* slot = &s_bk_tls_sockets[slot_index];
        uint32_t generation = s_bk_tls_generations[slot_index];
        slot->state = BK_NET_TLS_SOCKET_CLOSING;
        (void)rtos_unlock_mutex(&s_bk_tls_mutex);
        if (rtos_lock_mutex(&s_bk_tls_io_mutexes[slot_index]) == kNoErr) {
          if (rtos_lock_mutex(&s_bk_tls_mutex) == kNoErr) {
            if (slot->state == BK_NET_TLS_SOCKET_CLOSING &&
                slot->fd == socket_fd &&
                s_bk_tls_generations[slot_index] == generation) {
              bk_net_tls_free(slot);
              s_bk_tls_generations[slot_index] += 1u;
            }
            (void)rtos_unlock_mutex(&s_bk_tls_mutex);
          }
          bk_net_tls_release((size_t)slot_index);
        }
      } else {
        (void)rtos_unlock_mutex(&s_bk_tls_mutex);
      }
    }
    closesocket(socket_fd);
  }
}

static h2_pal_result_t bk_net_tls_wrap(void* user,
                                       h2_pal_net_socket_t socket_fd,
                                       const h2_pal_net_tls_config_t* config,
                                       uint32_t timeout_ms,
                                       h2_pal_net_socket_t* out_socket) {
  (void)user;
  if (socket_fd < 0 || config == NULL || out_socket == NULL ||
      config->server_name == NULL || config->server_name[0] == '\0' ||
      timeout_ms == 0u ||
      (config->root_ca_pem == NULL && config->root_ca_pem_len != 0u)) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  *out_socket = -1;
  if (config->verify != H2_PAL_NET_TLS_VERIFY_DEFAULT &&
      config->verify != H2_PAL_NET_TLS_VERIFY_REQUIRED &&
      config->verify != H2_PAL_NET_TLS_VERIFY_INSECURE_TEST_ONLY) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  bk_net_tls_init();
  uint64_t started_ms = bk_net_now_ms();
  uint64_t deadline_ms = started_ms + timeout_ms;
  int lock_result =
      bk_net_tls_take_mutex(&s_bk_tls_mutex, 1, timeout_ms, deadline_ms);
  if (lock_result != H2_PAL_OK) {
    return lock_result;
  }
  if (bk_net_tls_find(socket_fd) >= 0) {
    (void)rtos_unlock_mutex(&s_bk_tls_mutex);
    return H2_PAL_ERR_INVALID_STATE;
  }
  int slot_index = bk_net_tls_find_free();
  if (slot_index < 0) {
    (void)rtos_unlock_mutex(&s_bk_tls_mutex);
    return H2_PAL_ERR_NO_MEMORY;
  }
  bk_net_tls_socket_t* slot = &s_bk_tls_sockets[slot_index];
  if (rtos_trylock_mutex(&s_bk_tls_io_mutexes[slot_index]) != kNoErr) {
    (void)rtos_unlock_mutex(&s_bk_tls_mutex);
    return H2_PAL_ERR_UNAVAILABLE;
  }
  memset(slot, 0, sizeof(*slot));
  slot->state = BK_NET_TLS_SOCKET_CONFIGURING;
  slot->fd = socket_fd;
  s_bk_tls_generations[slot_index] += 1u;
  uint32_t generation = s_bk_tls_generations[slot_index];
  (void)rtos_unlock_mutex(&s_bk_tls_mutex);
  mbedtls_ssl_init(&slot->ssl);
  mbedtls_ssl_config_init(&slot->config);
  mbedtls_x509_crt_init(&slot->ca);
  h2_pal_result_t rc = bk_net_tls_copy_alpn(slot, config);
  int result = rc == H2_PAL_OK ? mbedtls_ssl_config_defaults(
                                     &slot->config, MBEDTLS_SSL_IS_CLIENT,
                                     MBEDTLS_SSL_TRANSPORT_STREAM,
                                     MBEDTLS_SSL_PRESET_DEFAULT)
                               : -1;
  if (result == 0) {
    mbedtls_ssl_conf_rng(&slot->config, bk_net_tls_random, slot);
    rc = bk_net_tls_load_ca(slot, config);
    if (rc == H2_PAL_OK &&
        config->verify != H2_PAL_NET_TLS_VERIFY_INSECURE_TEST_ONLY) {
      mbedtls_ssl_conf_verify(&slot->config, bk_net_tls_verify_dates, NULL);
    }
  } else if (rc == H2_PAL_OK) {
    rc = H2_PAL_ERR_IO;
  }
  if (rc == H2_PAL_OK && config->alpn != NULL && config->alpn[0] != '\0' &&
      mbedtls_ssl_conf_alpn_protocols(&slot->config, slot->alpn) != 0) {
    rc = H2_PAL_ERR_IO;
  }
  if (rc == H2_PAL_OK && mbedtls_ssl_setup(&slot->ssl, &slot->config) != 0) {
    rc = H2_PAL_ERR_IO;
  }
  if (rc == H2_PAL_OK &&
      mbedtls_ssl_set_hostname(&slot->ssl, config->server_name) != 0) {
    rc = H2_PAL_ERR_INVALID_ARG;
  }
  if (rc == H2_PAL_OK) {
    mbedtls_ssl_set_bio(&slot->ssl, slot, bk_net_tls_send_raw,
                        bk_net_tls_recv_raw, NULL);
#if defined(H2_BK_NET_TLS_CERT_TRACE)
    char message[192];
    (void)snprintf(message, sizeof(message),
                   "stage=tls_peer thread=%p fd=%d host=%s budget_ms=%u",
                   (void*)xTaskGetCurrentTaskHandle(), socket_fd,
                   config->server_name, (unsigned)timeout_ms);
    (void)h2_pal_log_write(h2_bk_platform_log_api(), H2_PAL_LOG_INFO, "pal/net",
                           message);
#endif
    uint32_t remaining_ms = bk_net_timeout_remaining_ms(deadline_ms);
    rc = remaining_ms == 0u
             ? H2_PAL_ERR_TIMEOUT
             : bk_net_tls_handshake(slot, remaining_ms, config->verify);
  }
  uint64_t random_ms = slot->random_ms;
  uint64_t bio_ms = slot->bio_ms;
  size_t random_calls = slot->random_calls;
  size_t bio_calls = slot->bio_calls;
  if (rtos_lock_mutex(&s_bk_tls_mutex) == kNoErr) {
    if (slot->state == BK_NET_TLS_SOCKET_CONFIGURING && slot->fd == socket_fd &&
        s_bk_tls_generations[slot_index] == generation) {
      if (rc != H2_PAL_OK) {
        bk_net_tls_free(slot);
        s_bk_tls_generations[slot_index] += 1u;
      } else {
        slot->state = BK_NET_TLS_SOCKET_ACTIVE;
        *out_socket = socket_fd;
      }
    } else {
      rc = H2_PAL_ERR_CLOSED;
    }
    (void)rtos_unlock_mutex(&s_bk_tls_mutex);
  } else {
    rc = H2_PAL_ERR_UNAVAILABLE;
  }
  bk_net_tls_release((size_t)slot_index);
  uint64_t completed_ms = bk_net_now_ms();
  if (rc != H2_PAL_OK ||
      (completed_ms >= started_ms && completed_ms - started_ms >= 1000u)) {
    char message[256];
    (void)snprintf(
        message, sizeof(message),
        "stage=tls_wrap elapsed_ms=%llu budget_ms=%u "
        "random_ms=%llu bio_ms=%llu random_calls=%zu bio_calls=%zu rc=%d",
        (unsigned long long)(completed_ms >= started_ms
                                 ? completed_ms - started_ms
                                 : 0u),
        (unsigned)timeout_ms, (unsigned long long)random_ms,
        (unsigned long long)bio_ms, random_calls, bio_calls, rc);
    (void)h2_pal_log_write(h2_bk_platform_log_api(),
                           rc == H2_PAL_OK ? H2_PAL_LOG_INFO : H2_PAL_LOG_WARN,
                           "pal/net", message);
  }
  return rc;
}

static bool bk_net_echo_reply(const uint8_t* bytes, size_t size,
                              const h2_pal_net_addr_t* target,
                              const h2_pal_net_addr_t* source,
                              const uint8_t request[8]) {
  const bool ipv6 = target->family == H2_PAL_NET_FAMILY_IPV6;
  if (source->family != target->family ||
      memcmp(source->ip, target->ip, ipv6 ? 16u : 4u) != 0 ||
      size < (ipv6 ? 40u : 20u) + 8u || (bytes[0] >> 4) != (ipv6 ? 6u : 4u))
    return false;
  /* Both lwIP raw socket families include the IP header. The remote Echo
   * Reply must return our eight-byte request, after any IP options. */
  const size_t ip_size = ipv6 ? 40u + ((size_t)bytes[4] << 8) + bytes[5]
                              : ((size_t)bytes[2] << 8) + bytes[3];
  if (ip_size != size ||
      (!ipv6 && ((size_t)(bytes[0] & 0x0fu) * 4u + 8u != size)))
    return false;
  const uint8_t* echo = bytes + size - 8u;
  return echo[0] == (ipv6 ? 129u : 0u) && echo[1] == 0u &&
         memcmp(echo + 4u, request + 4u, 4u) == 0;
}

static h2_pal_result_t bk_net_icmp_echo(
    void* user, const h2_pal_net_addr_t* addr, const h2_pal_net_bind_t* bind,
    uint32_t timeout_ms, h2_pal_net_icmp_echo_result_t* out_result) {
  (void)user;
  if (addr == NULL || timeout_ms == 0u || out_result == NULL)
    return H2_PAL_ERR_INVALID_ARG;
  *out_result = (h2_pal_net_icmp_echo_result_t){0};
  const bool bound = bind != NULL && bind->type != H2_PAL_NET_BIND_DEFAULT;
  if (bound && bind->type != H2_PAL_NET_BIND_NETIF)
    return H2_PAL_ERR_UNSUPPORTED;
  struct sockaddr_storage destination;
  socklen_t destination_len = 0u;
  int rc = h2_bk_net_to_sockaddr(addr, &destination, &destination_len);
  if (rc != H2_PAL_OK) return rc;
  const bool ipv6 = addr->family == H2_PAL_NET_FAMILY_IPV6;
  uint8_t packet[8] = {ipv6 ? 128u : 8u};
  rc = h2_pal_crypto_random(h2_bk_platform_crypto_api(), packet + 4u, 4u);
  if (rc != H2_PAL_OK) return rc;
  if (!ipv6) {
    const uint16_t checksum = inet_chksum(packet, sizeof(packet));
    memcpy(packet + 2u, &checksum, sizeof(checksum));
  }
  /* lwIP writes the ICMPv6 pseudo-header checksum for raw ICMPv6 sockets. */
  int protocol = IPPROTO_ICMP;
#if LWIP_IPV6
  if (ipv6) protocol = IPPROTO_ICMPV6;
#endif
  const int fd = socket(h2_bk_net_family(addr->family), SOCK_RAW, protocol);
  if (fd < 0) return H2_PAL_ERR_IO;
  const uint64_t started = bk_net_now_ms();
  const uint64_t deadline = started + timeout_ms;
  if (bound) {
    rc = bk_net_bind_interface(fd, bind->netif);
    if (rc == H2_PAL_ERR_NOT_FOUND) rc = H2_PAL_ERR_UNAVAILABLE;
    if (rc != H2_PAL_OK) goto done;
  }
  if (sendto(fd, packet, sizeof(packet), MSG_DONTWAIT,
             (struct sockaddr*)&destination,
             destination_len) != (int)sizeof(packet)) {
    rc = errno == ENETUNREACH || errno == EHOSTUNREACH ? H2_PAL_ERR_UNAVAILABLE
                                                       : H2_PAL_ERR_IO;
    goto done;
  }
  out_result->transmitted = 1u;
  for (;;) {
    const uint32_t remaining = bk_net_timeout_remaining_ms(deadline);
    rc = remaining != 0u ? wait_fd(fd, 0, remaining) : H2_PAL_ERR_TIMEOUT;
    if (rc == H2_PAL_ERR_WOULD_BLOCK) continue;
    if (rc != H2_PAL_OK) break;
    uint8_t reply[128];
    struct sockaddr_storage sender;
    socklen_t sender_len = sizeof(sender);
    const int count = recvfrom(fd, reply, sizeof(reply), MSG_DONTWAIT,
                               (struct sockaddr*)&sender, &sender_len);
    if (count < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
      rc = H2_PAL_ERR_IO;
      break;
    }
    h2_pal_net_addr_t source = {0};
    if (h2_bk_net_from_sockaddr((struct sockaddr*)&sender, &source) ==
            H2_PAL_OK &&
        bk_net_echo_reply(reply, (size_t)count, addr, &source, packet)) {
      out_result->received = 1u;
      break;
    }
  }
  out_result->elapsed_ms = (uint32_t)(bk_net_now_ms() - started);
done:
  closesocket(fd);
  return rc;
}

const h2_pal_net_api_t* h2_bk_platform_net_api(void) {
  bk_net_tls_init();
  static const h2_pal_net_vtable_t vtable = {
      .resolve_addr = bk_net_resolve_addr,
      .resolve_all = h2_bk_net_resolve_all,
      .resolve_start_family = bk_net_resolve_start_family,
      .resolve_poll_all = bk_net_resolve_poll_all,
      .get_host_addr_family = bk_net_get_host_addr_family,
      .resolve_start = bk_net_resolve_start,
      .resolve_poll = bk_net_resolve_poll,
      .resolve_close = bk_net_resolve_close,
      .get_host_addr = bk_net_get_host_addr,
      .icmp_echo = bk_net_icmp_echo,
      .udp_open = bk_net_udp_open,
      .udp_open_bound = bk_net_udp_open_bound,
      .udp_sendto = bk_net_udp_sendto,
      .udp_recvfrom = bk_net_udp_recvfrom,
      .udp_join_multicast = bk_net_udp_join_multicast,
      .tcp_open = bk_net_tcp_open,
      .tcp_open_bound = bk_net_tcp_open_bound,
      .tcp_connect = bk_net_tcp_connect,
      .tcp_send = bk_net_tcp_send,
      .tcp_send_timeout = bk_net_tcp_send_timeout,
      .tcp_recv = bk_net_tcp_recv,
      .tls_wrap = bk_net_tls_wrap,
      .close = bk_net_close,
      .tcp_listen = bk_net_tcp_listen,
      .tcp_accept = bk_net_tcp_accept,
  };
  static const h2_pal_net_api_t api = {
      .user = NULL,
      .vtable = &vtable,
  };
  return &api;
}
