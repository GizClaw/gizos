#ifndef H2_ESP_BOARD_MODEM_LIFECYCLE_H
#define H2_ESP_BOARD_MODEM_LIFECYCLE_H

#include "h2_pal.h"
#include <stdbool.h>
#include <stdint.h>

typedef struct {
  h2_pal_result_t (*open)(void* user, uint32_t timeout_ms);
  h2_pal_result_t (*close)(void* user, uint32_t timeout_ms);
  void (*failed_open)(void* user, h2_pal_result_t error);
} h2_board_modem_lifecycle_ops_t;

/* Resolve the default before open records a deadline or waits for its lock.
 * BUSY is admission failure, never permission to cut an OTA-held power rail. */
static inline h2_pal_result_t h2_board_modem_lifecycle_run(
    const h2_board_modem_lifecycle_ops_t* ops, void* user, uint32_t timeout_ms,
    bool opening) {
  if (opening && timeout_ms == 0u) timeout_ms = 45000u;
  const h2_pal_result_t rc =
      opening ? ops->open(user, timeout_ms) : ops->close(user, timeout_ms);
  if (opening && rc != H2_PAL_OK && rc != H2_PAL_ERR_BUSY)
    ops->failed_open(user, rc);
  return rc;
}

typedef struct {
  h2_pal_result_t (*lock)(uint32_t timeout_ms);
  h2_pal_result_t (*admit)(void);
  h2_pal_result_t (*close)(void* user, uint32_t timeout_ms);
  h2_pal_result_t (*unlock)(void);
} h2_board_modem_close_ops_t;

/* The admitted close owns all effects, including power-request changes.
 * Admission and those effects share the provider operation lock. */
static inline h2_pal_result_t h2_board_modem_close_run(
    const h2_board_modem_close_ops_t* ops, void* user, uint32_t timeout_ms) {
  h2_pal_result_t rc = ops->lock(timeout_ms);
  if (rc != H2_PAL_OK) return rc;
  rc = ops->admit();
  if (rc == H2_PAL_OK) rc = ops->close(user, timeout_ms);
  const h2_pal_result_t unlock_rc = ops->unlock();
  return rc != H2_PAL_OK ? rc : unlock_rc;
}

typedef struct {
  uint32_t (*remaining)(void* user);
  h2_pal_result_t (*dial)(void* user, uint32_t timeout_ms);
  h2_pal_result_t (*prepare_ipv4)(void* user);
} h2_board_modem_dial_ops_t;

/* An assigned IPv4 lease already succeeds on a dual-stack request. Only a
 * failed session can consume the one IPv4 retry. */
static inline h2_pal_result_t h2_board_modem_dial_run(
    const h2_board_modem_dial_ops_t* ops, void* user, bool dual_stack) {
  uint32_t remaining = ops->remaining(user);
  if (remaining == 0u) return H2_PAL_ERR_TIMEOUT;
  const uint32_t first_ms =
      dual_stack && remaining >= 4000u ? remaining - remaining / 3u : remaining;
  h2_pal_result_t rc = ops->dial(user, first_ms);
  if (!dual_stack || (rc != H2_PAL_ERR_IO && rc != H2_PAL_ERR_TIMEOUT) ||
      ops->remaining(user) == 0u)
    return rc;
  rc = ops->prepare_ipv4(user);
  if (rc != H2_PAL_OK) return rc;
  remaining = ops->remaining(user);
  return remaining != 0u ? ops->dial(user, remaining) : H2_PAL_ERR_TIMEOUT;
}

#endif
