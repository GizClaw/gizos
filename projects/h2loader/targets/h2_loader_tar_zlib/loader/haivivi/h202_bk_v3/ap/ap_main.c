#include "h2_bk7258_board.h"
#include "h2_h202_board_config.h"
#include "h2_runtime.h"
#include "h2_pal_unsupported.h"
#include "h2_loader_boot.h"

/* The caller holds the operation mutex. Core owns durable success/confirmation.
 */
static int loader_startup_attempt(h2_loader_t* loader,
                                  const h2_pal_sync_api_t* sync,
                                  h2_pal_mutex_t* mutex,
                                  h2_loader_startup_action_t* action,
                                  int* startup_result, bool* ready) {
  *ready = false;
  *startup_result = h2_loader_startup(loader, action);
  if (*startup_result != H2_PAL_OK) {
    (void)h2_loader_set_last_result(loader, *startup_result);
  }
  int rc = h2_pal_mutex_unlock(sync, mutex);
  if (rc != H2_PAL_OK) {
    return rc;
  }
  *ready = *startup_result == H2_PAL_OK ||
           *action == H2_LOADER_STARTUP_ACTION_COMMAND_MODE;
  return H2_PAL_OK;
}

static int loader_failed_attempt(h2_loader_t* loader,
                                 const h2_pal_sync_api_t* sync,
                                 h2_pal_mutex_t* mutex, int result) {
  (void)h2_loader_set_last_result(loader, result);
  return h2_pal_mutex_unlock(sync, mutex);
}

#ifndef H2_H202_LOADER_HOST_TEST
#include "h2_bk_platform_core.h"
#include "h2_pal_unsupported.h"
#include "h2_bk_platform_image.h"
#include "h2_device_boot_policy.h"
#include "h2_h202_loader_uart.h"
#include "h2_bk_target_task_policy.h"
#include "h2_loader_boot.h"
#include "h2_loader_command.h"
#include "h2_loader_package.h"
#include "h2_loader_memory_stage.h"
#include "h2_loader_ble.h"
#include "h2loader_bleikcp_internal.h"
#include "core/h2_pal_errors.h"

#include "bk_private/bk_init.h"
#include "driver/flash.h"
#include "driver/wdt.h"
#include "mbedtls/sha256.h"
#include "os/os.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define H2_H202_LOADER_LOG printf

static void h2_bk_serial_log_string(int port, const char* string) {
  (void)port;
  H2_H202_LOADER_LOG("%s", string);
}

#define emergency_uart_write_string h2_bk_serial_log_string

#define H2_BK_COREDUMP_ADDR H2_H202_COREDUMP_ADDR
#define H2_BK_COREDUMP_SIZE H2_H202_COREDUMP_SIZE
#define H2_BK_FLASH_SECTOR_SIZE 4096u
#define H2_BK_STAGE_PATH "/dl/update.tar.zlib"
#define H2_BK_STAGE_PREV_PATH "/dl/update.tar.zlib.prev"
#define H2_BK_STARTUP_RETRY_DELAY_MS 10000u
#define H2_H202_STAGE_MEMORY_LIMIT (6u * 1024u * 1024u)

static h2_pal_fs_api_t s_h2loader_fs;
static h2_runtime_t* s_runtime;
static h2_device_boot_policy_t s_boot;
static h2_loader_t s_h2loader;
static h2_loader_command_t s_h2loader_command;
static void* s_h2loader_ble_service;
static h2_pal_mutex_t* s_h2loader_operation_mutex;
static mbedtls_sha256_context s_command_sha;
static int s_h2loader_startup_error;
static char s_h2loader_startup_error_stage[24] = "none";
static volatile int s_h2loader_file_points_ready;
static volatile int s_h2loader_mount_in_progress;

static const char* startup_action_name(h2_loader_startup_action_t action) {
  switch (action) {
    case H2_LOADER_STARTUP_ACTION_COMMAND_MODE:
      return "command";
    case H2_LOADER_STARTUP_ACTION_REBOOTING_APP:
      return "rebooting_app";
    case H2_LOADER_STARTUP_ACTION_REBOOTING_H2LOADER:
      return "rebooting_h2loader";
    default:
      return "unknown";
  }
}

static void on_event(void* user, h2_loader_startup_event_t event, int code) {
  char line[80];

  (void)user;
  /* SDK force_feed also starts the AON watchdog without periodic servicing. */
  (void)bk_wdt_feed();

  snprintf(line, sizeof(line), "H2_BK_H2LOADER_EVENT event=%d code=%d\r\n",
           (int)event, code);
  emergency_uart_write_string(0, line);
}

static void install_progress(void* user, const h2_bundle_entry_t* entry,
                             const h2_bundle_install_stats_t* stats) {
  char line[160];

  (void)user;
  (void)bk_wdt_feed();

  if (entry == NULL || stats == NULL) {
    return;
  }
  snprintf(
      line, sizeof(line),
      "H2_BK_H2LOADER_INSTALL entry=%lu files=%lu payload=%llu path=%s\r\n",
      (unsigned long)stats->entry_count, (unsigned long)stats->file_count,
      (unsigned long long)stats->payload_bytes, entry->path);
  emergency_uart_write_string(0, line);
}

static void record_startup_error(const char* stage, int rc) {
  char line[96];

  s_h2loader_startup_error = rc;
  snprintf(s_h2loader_startup_error_stage,
           sizeof(s_h2loader_startup_error_stage), "%s",
           stage != NULL ? stage : "unknown");
  snprintf(line, sizeof(line),
           "H2_BK_H2LOADER_STARTUP_ERROR stage=%s rc=%d\r\n",
           s_h2loader_startup_error_stage, rc);
  emergency_uart_write_string(0, line);
}

static void clear_startup_error(void) {
  s_h2loader_startup_error = H2_PAL_OK;
  snprintf(s_h2loader_startup_error_stage,
           sizeof(s_h2loader_startup_error_stage), "none");
}

#ifndef H2_H202_LOADER_MOUNT
#define H2_H202_LOADER_MOUNT board_mount_file_point
static int board_mount_file_point(void* user, const char* path) {
  (void)user;
  return h2_pal_fs_prepare(&s_h2loader_fs, path);
}
#endif

#ifndef H2_H202_LOADER_CLEAR_DATA
#define H2_H202_LOADER_CLEAR_DATA board_clear_data
static int board_clear_data(void* user, const char* path) {
  (void)user;
  return h2_pal_fs_clear(&s_h2loader_fs, path);
}
#endif

static int try_mount_file_point(const char* stage, const char* path) {
  int rc;

  rc = H2_H202_LOADER_MOUNT(NULL, path);
  if (rc == H2_PAL_OK) {
    return H2_PAL_OK;
  }
  record_startup_error(stage, rc);
  return rc;
}

static int try_mount_startup_file_points(void) {
  int rc;

  if (s_h2loader_file_points_ready) {
    clear_startup_error();
    return H2_PAL_OK;
  }
  if (s_h2loader_mount_in_progress) {
    return s_h2loader_startup_error != H2_PAL_OK ? s_h2loader_startup_error
                                                 : H2_PAL_ERR_INVALID_STATE;
  }

  s_h2loader_mount_in_progress = 1;
  rc = try_mount_file_point("mount_dl", "/dl");

  if (rc == H2_PAL_OK) {
    rc = try_mount_file_point("mount_data", "/data");
  }
  if (rc == H2_PAL_OK) {
    s_h2loader_file_points_ready = 1;
    clear_startup_error();
  } else {
    s_h2loader_file_points_ready = 0;
  }
  s_h2loader_mount_in_progress = 0;
  return rc;
}

static void wait_forever(void) {
  for (;;) {
    rtos_delay_milliseconds(1000);
  }
}

static int command_digest_start(void* user) {
  (void)user;
  mbedtls_sha256_init(&s_command_sha);
  return mbedtls_sha256_starts(&s_command_sha, 0) == 0 ? H2_PAL_OK
                                                       : H2_PAL_ERR_IO;
}

static int command_digest_update(void* user, const uint8_t* data, size_t len) {
  (void)user;
  if (data == NULL && len != 0u) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  (void)bk_wdt_feed();

  return mbedtls_sha256_update(&s_command_sha, data, len) == 0 ? H2_PAL_OK
                                                               : H2_PAL_ERR_IO;
}

static int command_digest_finish(void* user, uint8_t out_digest[32]) {
  (void)user;
  if (out_digest == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  return mbedtls_sha256_finish(&s_command_sha, out_digest) == 0 ? H2_PAL_OK
                                                                : H2_PAL_ERR_IO;
}

static void command_digest_abort(void* user) {
  (void)user;
  mbedtls_sha256_free(&s_command_sha);
}

static uint64_t command_now_ms(void* user) {
  (void)user;
  return (uint64_t)rtos_get_time();
}

static void command_sleep_ms(void* user, uint32_t delay_ms) {
  (void)user;
  rtos_delay_milliseconds(delay_ms);
}

static h2_pal_result_t coredump_disk_get_partition(
    void* user, uint32_t partition_id, h2_pal_disk_partition_t* out_partition) {
  (void)user;
  if (partition_id != H2_BK_COREDUMP_ADDR || out_partition == NULL) {
    return H2_PAL_ERR_NOT_FOUND;
  }
  memset(out_partition, 0, sizeof(*out_partition));
  out_partition->id = H2_BK_COREDUMP_ADDR;
  out_partition->flags =
      H2_PAL_DISK_PARTITION_FLAG_READABLE | H2_PAL_DISK_PARTITION_FLAG_ERASABLE;
  out_partition->size = H2_BK_COREDUMP_SIZE;
  out_partition->erase_block_size = H2_BK_FLASH_SECTOR_SIZE;
  out_partition->write_alignment = 1u;
  snprintf(out_partition->name, sizeof(out_partition->name), "coredump");
  return H2_PAL_OK;
}

static h2_pal_result_t coredump_disk_read(void* user, uint32_t partition_id,
                                          uint64_t offset, void* data,
                                          size_t len) {
  (void)user;
  if (partition_id != H2_BK_COREDUMP_ADDR || data == NULL ||
      offset > H2_BK_COREDUMP_SIZE || len > H2_BK_COREDUMP_SIZE - offset) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  return bk_flash_read_bytes(H2_BK_COREDUMP_ADDR + (uint32_t)offset, data,
                             (uint32_t)len) == 0
             ? H2_PAL_OK
             : H2_PAL_ERR_IO;
}

static h2_pal_result_t coredump_disk_erase(void* user, uint32_t partition_id,
                                           uint64_t offset, uint64_t len) {
  flash_protect_type_t protect;
  int rc;

  (void)user;
  if (partition_id != H2_BK_COREDUMP_ADDR || offset > H2_BK_COREDUMP_SIZE ||
      len > H2_BK_COREDUMP_SIZE - offset ||
      (offset % H2_BK_FLASH_SECTOR_SIZE) != 0u ||
      (len % H2_BK_FLASH_SECTOR_SIZE) != 0u) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  protect = bk_flash_get_protect_type();
  rc = bk_flash_set_protect_type(FLASH_PROTECT_NONE);
  for (uint64_t off = offset; rc == 0 && off < offset + len;
       off += H2_BK_FLASH_SECTOR_SIZE) {
    rc = bk_flash_erase_sector(H2_BK_COREDUMP_ADDR + (uint32_t)off);
  }
  const int restore_rc = bk_flash_set_protect_type(protect);
  return rc == 0 && restore_rc == 0 ? H2_PAL_OK : H2_PAL_ERR_IO;
}

static h2_pal_result_t coredump_disk_unsupported(void* user,
                                                 uint32_t partition_id) {
  (void)user;
  (void)partition_id;
  return H2_PAL_ERR_UNSUPPORTED;
}

static h2_pal_result_t coredump_disk_write(void* user, uint32_t partition_id,
                                           uint64_t offset, const void* data,
                                           size_t len) {
  (void)user;
  (void)partition_id;
  (void)offset;
  (void)data;
  (void)len;
  return H2_PAL_ERR_UNSUPPORTED;
}

static const h2_pal_disk_vtable_t s_coredump_disk_vtable = {
    .get_partition = coredump_disk_get_partition,
    .read = coredump_disk_read,
    .erase = coredump_disk_erase,
    .write = coredump_disk_write,
    .flush = coredump_disk_unsupported,
};

static const h2_pal_disk_api_t s_coredump_disk = {
    .vtable = &s_coredump_disk_vtable,
};

static void h2loader_startup_worker(void* user) {
  h2_pal_firmware_info_t firmware_info;
  char device_uid[13];
  const h2_pal_mem_api_t* allocator = h2_bk_platform_psram_allocator();
  const h2_pal_fs_api_t* install_fs = &s_h2loader_fs;
  const bool volatile_stage = !h2_bk7258_board_sd_present();
  int rc;
  if (volatile_stage) {
    h2_loader_memory_stage_t* memory_stage = NULL;
    rc = h2_loader_memory_stage_create(allocator, H2_H202_STAGE_MEMORY_LIMIT,
                                       &memory_stage);
    if (rc != H2_PAL_OK) {
      record_startup_error("memory_stage", rc);
      wait_forever();
    }
    install_fs = h2_loader_memory_stage_fs(memory_stage);
    clear_startup_error();
    emergency_uart_write_string(0, "H2_BK_H2LOADER_STORAGE stage=psram\r\n");
  }
  h2_loader_config_t config = {
      .package =
          {
              .fs = install_fs,
              .allocator = allocator,
              .digest =
                  {
                      .start = command_digest_start,
                      .update = command_digest_update,
                      .finish = command_digest_finish,
                      .abort = command_digest_abort,
                  },
              .app_entry_path = "app/bk/app_ab_crc.rbl",

              .clear_data = H2_H202_LOADER_CLEAR_DATA,
          },
      .pref = s_runtime->pref,
      .power = h2_bk_platform_power_api(),
      .board = H2_H202_BOARD_NAME,
      .target = "bk7258",
      .chip = "bk7258",
      .h2loader_partition_id = 1u,
      .app_partition_id = 2u,
      .active_identity =
          {
              .format = 1u,
              .role = H2_LOADER_IMAGE_ROLE_H2LOADER,
              .board = H2_H202_BOARD_NAME,
              .target = "bk7258",
          },
      .confirm_user = &s_boot,
      .confirm_active_image = h2_device_boot_policy_confirm,
      .mount_file_point = volatile_stage ? NULL : H2_H202_LOADER_MOUNT,
      .on_event = on_event,
      .volatile_app_stage = volatile_stage,
      .hardware_capabilities =
          H2_LOADER_CAPABILITY_UART | H2_LOADER_CAPABILITY_BLE,
  };
  h2_loader_command_config_t command_config = {
      .loader = &s_h2loader,
      .fs = install_fs,
      .http = s_runtime->http,
      .wifi = s_runtime->wifi_sta,
      .wifi_settings = s_runtime->wifi_settings,
      .disk = &s_coredump_disk,
      .digest =
          {
              .start = command_digest_start,
              .update = command_digest_update,
              .finish = command_digest_finish,
              .abort = command_digest_abort,
          },
      .now_ms = command_now_ms,
      .sleep_ms = command_sleep_ms,
      .coredump_partition_id = H2_BK_COREDUMP_ADDR,
  };

  (void)user;

  rc = h2_loader_pal_device_uid(s_runtime->device_identity, device_uid);
  if (rc != H2_PAL_OK) {
    record_startup_error("device_uid", rc);
    wait_forever();
  }
  config.device_uid = device_uid;
  const h2_pal_mutex_config_t operation_mutex_config = {
      .name = "h2loader-operation",
      .allocator = s_runtime->mem,
      .flags = H2_PAL_MUTEX_FLAG_RECURSIVE,
  };
  rc = h2_pal_mutex_create(s_runtime->sync, &operation_mutex_config,
                           &s_h2loader_operation_mutex);
  if (rc != H2_PAL_OK) {
    record_startup_error("operation_mutex", rc);
    wait_forever();
  }
  command_config.operation_sync = s_runtime->sync;
  command_config.operation_mutex = s_h2loader_operation_mutex;
  rc = h2_pal_mutex_lock(s_runtime->sync, s_h2loader_operation_mutex);
  if (rc != H2_PAL_OK) {
    record_startup_error("initialization_lock", rc);
    wait_forever();
  }
  const h2_device_boot_policy_config_t boot = {
      .app_entry_path = config.package.app_entry_path,
      .fs = install_fs,
      .pref = s_runtime->pref,
      .image = s_runtime->image,
      .power = config.power,
      .time = s_runtime->time,
      .allocator = config.package.allocator,
      .loader_partition_id = config.h2loader_partition_id,
      .app_partition_id = config.app_partition_id,
      .digest_feed_watchdog = 1,
      .flags = H2_DEVICE_BOOT_PREPARE_SELECTION,
      .loader_identity = H2_DEVICE_IDENTITY_PADDED_WINDOW,
  };
  rc = h2_device_boot_policy_init(&s_boot, &boot);
  if (rc != H2_PAL_OK) {
    (void)h2_pal_mutex_unlock(s_runtime->sync, s_h2loader_operation_mutex);
    record_startup_error("boot_policy", rc);
    wait_forever();
  }
  config.power = &s_boot.power;
  config.package.app_writer = h2_device_boot_policy_legacy_app_writer(&s_boot);
  config.package.image_reader = &s_boot.pal.image_reader;
  config.package.image_writer = &s_boot.pal.image_writer;
  rc = h2_pal_firmware_info_get_current(s_runtime->firmware_info,
                                        &firmware_info);
  if (rc != H2_PAL_OK) {
    (void)h2_pal_mutex_unlock(s_runtime->sync, s_h2loader_operation_mutex);
    record_startup_error("firmware_info", rc);
    wait_forever();
  }
  rc = h2_device_boot_policy_current_identity(
      &s_boot, H2_LOADER_IMAGE_ROLE_H2LOADER, config.board, config.target,
      firmware_info.version, &config.active_identity);
  if (rc != H2_PAL_OK) {
    (void)h2_pal_mutex_unlock(s_runtime->sync, s_h2loader_operation_mutex);
    record_startup_error("active_identity", rc);
    wait_forever();
  }

  rc = h2_loader_init(&s_h2loader, &config);
  if (rc != H2_PAL_OK) {
    (void)h2_pal_mutex_unlock(s_runtime->sync, s_h2loader_operation_mutex);
    record_startup_error("loader_init", rc);
    wait_forever();
  }
  emergency_uart_write_string(0,
                              "H2_BK_H2LOADER_STEP stage=loader_init rc=0\r\n");
  h2_bundle_installer_set_progress(&s_h2loader.package.installer,
                                   install_progress, NULL);
  rc = h2_h202_loader_uart_start(s_runtime, &s_h2loader_command,
                                 &command_config);
  if (rc != H2_PAL_OK) {
    (void)h2_pal_mutex_unlock(s_runtime->sync, s_h2loader_operation_mutex);
    record_startup_error("iostreamikcp", rc);
    wait_forever();
  }
  emergency_uart_write_string(
      0, "H2_BK_H2LOADER_STEP stage=iostreamikcp_start rc=0\r\n");
  rc = h2_pal_mutex_unlock(s_runtime->sync, s_h2loader_operation_mutex);
  if (rc != H2_PAL_OK) {
    record_startup_error("initialization_unlock", rc);
    wait_forever();
  }

  for (;;) {
    h2_loader_startup_action_t action = H2_LOADER_STARTUP_ACTION_COMMAND_MODE;
    char line[96];

    rc = h2_pal_mutex_lock(s_runtime->sync, s_h2loader_operation_mutex);
    if (rc != H2_PAL_OK) {
      record_startup_error("startup_lock", rc);
      wait_forever();
    }
    rc = volatile_stage ? H2_PAL_OK : try_mount_startup_file_points();
    if (!volatile_stage && rc == H2_PAL_OK) {
      emergency_uart_write_string(0,
                                  "H2_BK_H2LOADER_STEP stage=mount rc=0\r\n");

      rc = h2_loader_package_recover_publish(&s_h2loader_fs, s_runtime->pref,
                                             s_runtime->mem, H2_BK_STAGE_PATH,
                                             H2_BK_STAGE_PREV_PATH);
      if (rc != H2_PAL_OK) {
        record_startup_error("publish_recover", rc);
        int unlock_rc = loader_failed_attempt(&s_h2loader, s_runtime->sync,
                                              s_h2loader_operation_mutex, rc);
        if (unlock_rc != H2_PAL_OK) {
          record_startup_error("publish_unlock", unlock_rc);
          wait_forever();
        }
        rtos_delay_milliseconds(H2_BK_STARTUP_RETRY_DELAY_MS);
        continue;
      }
      emergency_uart_write_string(
          0, "H2_BK_H2LOADER_STEP stage=publish_recover rc=0\r\n");
    } else if (rc != H2_PAL_OK) {
      record_startup_error("mount", rc);
      int unlock_rc = loader_failed_attempt(&s_h2loader, s_runtime->sync,
                                            s_h2loader_operation_mutex, rc);
      if (unlock_rc != H2_PAL_OK) {
        record_startup_error("mount_unlock", unlock_rc);
        wait_forever();
      }
      emergency_uart_write_string(0,
                                  "H2_BK_H2LOADER_STEP stage=mount_retry\r\n");
      rtos_delay_milliseconds(H2_BK_STARTUP_RETRY_DELAY_MS);
      continue;
    }

    record_startup_error("startup_begin", H2_PAL_ERR_INVALID_STATE);
    /* A successful startup can reboot without returning. Keep this
     * in-progress diagnostic local; persist only an actual failure. */
    emergency_uart_write_string(
        0, "H2_BK_H2LOADER_STEP stage=startup_begin rc=0\r\n");
    bool ready = false;
    int unlock_rc = loader_startup_attempt(&s_h2loader, s_runtime->sync,
                                           s_h2loader_operation_mutex, &action,
                                           &rc, &ready);
    if (unlock_rc != H2_PAL_OK) {
      record_startup_error("startup_unlock", unlock_rc);
      wait_forever();
    }
    if (rc == H2_PAL_OK) {
      clear_startup_error();
    } else {
      record_startup_error("startup", rc);
    }
    snprintf(line, sizeof(line), "H2_BK_H2LOADER_READY rc=%d action=%s\r\n", rc,
             startup_action_name(action));
    emergency_uart_write_string(0, line);
    if (ready) {
      if (action == H2_LOADER_STARTUP_ACTION_COMMAND_MODE) {
        const h2loader_app_command_service_api_t* command_service =
            h2loader_bleikcp_command_service();
        if (command_service == NULL) {
          rc = H2_PAL_ERR_UNSUPPORTED;
        } else if (command_service->open == NULL) {
          rc = H2_PAL_ERR_INVALID_ARG;
        } else {
          rc = command_service->open(
              command_service->user, s_runtime, &command_config,
              H2_H202_BOARD_NAME,
              H2_LOADER_CAPABILITY_UART | H2_LOADER_CAPABILITY_BLE,
              &s_h2loader_ble_service);
        }
        if (rc != H2_PAL_OK) {
          (void)snprintf(
              line, sizeof(line),
              "H2_BK_H2LOADER_STEP stage=bleikcp_start rc=%d recovery=uart\r\n",
              rc);
          emergency_uart_write_string(0, line);
        } else {
          emergency_uart_write_string(
              0, "H2_BK_H2LOADER_STEP stage=bleikcp_start rc=0\r\n");
        }
      }
      break;
    }
    rtos_delay_milliseconds(H2_BK_STARTUP_RETRY_DELAY_MS);
  }

  wait_forever();
}

#endif /* H2_H202_LOADER_HOST_TEST */

/* Loader owns only update/recovery services; business providers live in App. */
static int loader_runtime_config(h2_runtime_config_t* config) {
  int rc = h2_bk7258_board_init();
  if (rc != H2_PAL_OK) return rc;
  rc = h2_bk7258_board_fs_init(&s_h2loader_fs);
  if (rc == H2_PAL_OK) rc = h2_bk_platform_boot_startup();
  if (rc != H2_PAL_OK) return rc;
  *config = (h2_runtime_config_t){
      .board = H2_H202_BOARD_NAME,
      .target = "bk7258",
      .chip = "bk7258",
      .firmware_info = h2_bk_platform_firmware_info_api(),
      .device_identity = h2_bk_platform_device_identity_api(),
      .image = h2_bk_platform_image_api(),
      .io_stream = h2_bk_platform_io_stream_api(),
      .mem = h2_bk_platform_default_allocator(),
      .log = h2_bk_platform_log_api(),
      .time = h2_bk_platform_time_api(),
      .task = h2_bk_platform_task_api(),
      .queue = h2_bk_platform_queue_api(),
      .sync = h2_bk_platform_sync_api(),
      .pref = h2_bk_platform_pref_api(),
      .crypto = h2_bk_platform_crypto_api(),
      .ble_host = h2_bk_platform_ble(),
#if defined(H2_BK7258_BOARD_BLE_LOCAL_NAME)
      .ble_local_name = H2_BK7258_BOARD_BLE_LOCAL_NAME(),
#endif
      .system_event = h2_bk_platform_system_event_api(),
      .power = h2_bk_platform_power_api(),
      .fs = &s_h2loader_fs,
      .switch_api = h2_pal_unsupported_switch_api(),
      .timer = h2_pal_unsupported_timer_api(),
      .disk = h2_pal_unsupported_disk_api(),
      .http = h2_pal_unsupported_http_api(),
      .net = h2_pal_unsupported_net_api(),
      .netif = h2_pal_unsupported_netif_api(),
      .mqtt = h2_pal_unsupported_mqtt_api(),
      .webrtc = h2_pal_unsupported_webrtc_api(),
      .wifi_sta = h2_pal_unsupported_wifi_sta_api(),
      .wifi_ap = h2_pal_unsupported_wifi_ap_api(),
      .wifi_csi = h2_pal_unsupported_wifi_csi_api(),
      .wifi_settings = h2_pal_unsupported_wifi_settings_api(),
      .modem = h2_pal_unsupported_modem_api(),
      .display = h2_pal_unsupported_display_api(),
      .audio = h2_pal_unsupported_audio_api(),
      .audio_decoder = h2_pal_unsupported_audio_decoder_api(),
      .periph = h2_pal_unsupported_periph_api(),
      .button = h2_pal_unsupported_button_api(),
      .touch = h2_pal_unsupported_touch_api(),
      .buzzer = h2_pal_unsupported_buzzer_api(),
      .nfc = h2_pal_unsupported_nfc_api(),
      .nfc_card_emulation = h2_pal_unsupported_nfc_card_emulation_api(),
      .imu = h2_pal_unsupported_imu_api(),
      .gpio_irq = h2_pal_unsupported_gpio_irq_api(),
      .led = h2_pal_unsupported_led_api(),
      .pwm_switch = h2_pal_unsupported_pwm_switch_api(),
      .input = h2_pal_unsupported_input_api(),
      .video_decoder = h2_pal_unsupported_video_decoder_api(),
  };
  return H2_PAL_OK;
}

#ifndef H2_H202_LOADER_HOST_TEST
static void h2loader_ap_entry(void* user) {
  h2_runtime_config_t runtime_config;

  (void)user;

  emergency_uart_write_string(0, "H2_BK_AP_ENTRY_EMERG image=h2loader\r\n");
  rtos_delay_milliseconds(500);
  emergency_uart_write_string(0, "H2_BK_AP_BOOT image=h2loader\r\n");

  emergency_uart_write_string(
      0, "H2_BK_H2LOADER_STEP stage=runtime_config begin\r\n");
  int rc = loader_runtime_config(&runtime_config);
  emergency_uart_write_string(
      0, "H2_BK_H2LOADER_STEP stage=runtime_config end\r\n");
  if (rc != H2_PAL_OK) {
    record_startup_error("runtime_config", rc);
    wait_forever();
  }
  emergency_uart_write_string(
      0, "H2_BK_H2LOADER_STEP stage=runtime_init begin\r\n");
  rc = h2_runtime_init(&runtime_config, &s_runtime);
  emergency_uart_write_string(0,
                              "H2_BK_H2LOADER_STEP stage=runtime_init end\r\n");
  if (rc != H2_PAL_OK) {
    record_startup_error("runtime_init", rc);
    wait_forever();
  }

  h2loader_startup_worker(NULL);
}

int main(void) {
  /* Install before bk_init() and before the entry task below, which takes
   * its bk/h2loader row from this policy. */
  h2_pal_result_t rc = h2_bk_target_task_policy_install();
  if (rc != H2_PAL_OK) {
    return -1;
  }
  emergency_uart_write_string(0,
                              "H2_BK_AP_MAIN_EMERG stage=before_bk_init\r\n");
  os_printf("H2_BK_AP_MAIN stage=before_bk_init\r\n");
  bk_init();
  emergency_uart_write_string(0, "H2_BK_AP_MAIN_EMERG stage=after_bk_init\r\n");
  printf("H2_BK_RESET_REASON reason=0x%02lx\r\n",
         (unsigned long)bk_misc_get_reset_reason());
  os_printf("H2_BK_AP_MAIN stage=after_bk_init\r\n");
  h2_pal_task_t* entry_task = NULL;
  const h2_pal_task_options_t entry_options = {
      .name = "bk/h2loader",
      .min_stack_size = 24u * 1024u,
  };
  rc = h2_pal_task_start(h2_bk_platform_task_api(), &entry_options,
                         h2loader_ap_entry, NULL, &entry_task);
  if (rc != H2_PAL_OK) {
    char line[96];
    (void)snprintf(line, sizeof(line),
                   "H2_BK_BOARD_ENTRY_FAIL image=h2loader rc=%d\r\n", rc);
    emergency_uart_write_string(0, line);
    os_printf("%s", line);
  }
  return 0;
}

#endif /* H2_H202_LOADER_HOST_TEST */
