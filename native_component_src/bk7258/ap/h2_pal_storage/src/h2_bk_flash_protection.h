#ifndef H2_BK_FLASH_PROTECTION_H
#define H2_BK_FLASH_PROTECTION_H

#include "core/h2_pal_errors.h"

#if defined(H2_BK_DISK_HOST_TEST)
#include "h2_bk_disk_test_sdk.h"
#elif defined(H2_BK_FLASH_FS_HOST_TEST)
#include "h2_bk_flash_fs_test_sdk.h"
#else
#include "driver/flash.h"
#endif

#include <stdbool.h>

typedef struct h2_bk_flash_protection {
  flash_protect_type_t previous;
  bool pending;
} h2_bk_flash_protection_t;

static inline h2_pal_result_t h2_bk_flash_protection_restore(
    h2_bk_flash_protection_t* protection) {
  if (!protection->pending) return H2_PAL_OK;
  if (bk_flash_set_protect_type(protection->previous) != 0)
    return H2_PAL_ERR_IO;
  protection->pending = false;
  return H2_PAL_OK;
}

static inline h2_pal_result_t h2_bk_flash_protection_open(
    h2_bk_flash_protection_t* protection) {
  /* A failed cleanup can leave protection at NONE. Restore the saved mode
   * before capturing the mode for the next operation. */
  if (h2_bk_flash_protection_restore(protection) != H2_PAL_OK)
    return H2_PAL_ERR_IO;
  protection->previous = bk_flash_get_protect_type();
  protection->pending = true;
  if (bk_flash_set_protect_type(FLASH_PROTECT_NONE) != 0) {
    (void)h2_bk_flash_protection_restore(protection);
    return H2_PAL_ERR_IO;
  }
  return H2_PAL_OK;
}

#endif
