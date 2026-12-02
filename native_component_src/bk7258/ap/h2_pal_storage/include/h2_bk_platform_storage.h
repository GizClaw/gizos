#ifndef H2_BK_PLATFORM_STORAGE_H
#define H2_BK_PLATFORM_STORAGE_H
#include "os/h2_pal_disk.h"
#include "os/h2_pal_fs.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct h2_bk_disk_region {
  uint32_t id, offset, size;
  const char* name;
} h2_bk_disk_region_t;
/* The board owns physical geometry. Configure once before publishing the API;
 * an identical later configuration is harmless. The name is copied. */
int h2_bk_platform_disk_configure(const h2_bk_disk_region_t* region);
const h2_pal_disk_api_t* h2_bk_platform_disk_api(void);

typedef struct h2_bk_flash_fs_config {
  uint32_t offset;
  uint32_t size;
  const char* mount_path;
  h2_pal_fs_api_t fallback;
  bool format_if_blank;
} h2_bk_flash_fs_config_t;
/** Publish one flat LittleFS volume on a sector-aligned region of on-chip
 * Flash. Paths outside mount_path use the injected fallback when available.
 * mount_path and the fallback backend are borrowed until deinit. The owner
 * serializes all filesystem calls. Only a completely erased region may be
 * initialized automatically when format_if_blank is enabled. */
int h2_bk_platform_flash_fs_init(const h2_bk_flash_fs_config_t* config,
                                 h2_pal_fs_api_t* out_fs);
int h2_bk_platform_flash_fs_deinit(void);

typedef struct h2_bk_sd_mount {
  const char* path;
  const char* native_path;
} h2_bk_sd_mount_t;
typedef struct h2_bk_sd_fs_config {
  const char* drive;
  const char* root;
  const h2_bk_sd_mount_t* mounts;
  size_t mount_count;
  /** Optional board callbacks, used before any mount or format attempt. */
  int (*select_pins)(void);
  bool (*card_present)(void);
} h2_bk_sd_fs_config_t;
/* Configuration strings are borrowed for the filesystem lifetime. Each mount
 * maps a logical path prefix onto a board-selected FATFS directory. */
int h2_bk_platform_sd_fs_init(const h2_bk_sd_fs_config_t* config,
                              h2_pal_fs_api_t* out_fs);
int h2_bk_platform_sd_fs_mount(void* user, const char* path);
/** Check the factory card by mounting its volume without creating directories.
 * On mount failure, try formatting the still-inserted card once and remount.
 * The caller serializes filesystem use and releases the volume after the check.
 */
int h2_bk_platform_sd_fs_factory_mount(const char* path);
int h2_bk_platform_sd_fs_clear(void* user, const char* path);
void h2_bk_platform_sd_fs_prepare(void);
void h2_bk_platform_sd_fs_release(void);
#ifdef __cplusplus
}
#endif
#endif
