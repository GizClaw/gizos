#include "h2_bk_platform_storage.h"

#ifndef H2_BK_FLASH_FS_ENABLED
#define H2_BK_FLASH_FS_ENABLED 0
#endif

#if H2_BK_FLASH_FS_ENABLED
#ifdef H2_BK_FLASH_FS_HOST_TEST
#include "h2_bk_flash_fs_test_sdk.h"
#else
#include "driver/flash.h"
#endif
#include "lfs.h"

#include <limits.h>
#include <string.h>

#define FLASH_SECTOR_SIZE 4096u
#define FLASH_ADDRESS_LIMIT 0x1000000u

static struct lfs_config s_config;
static lfs_t s_lfs;
static lfs_file_t s_file;
static h2_bk_flash_fs_config_t s_volume;
static size_t s_mount_len;
static bool s_mounted;
static bool s_open;
static flash_protect_type_t s_protection;
static bool s_protection_pending;

static int flash_address(const struct lfs_config* cfg, lfs_block_t block,
                         lfs_off_t off, lfs_size_t size, uint32_t* address) {
  const h2_bk_flash_fs_config_t* volume = cfg->context;
  if (block >= cfg->block_count || off > FLASH_SECTOR_SIZE ||
      size > FLASH_SECTOR_SIZE - off)
    return LFS_ERR_INVAL;
  *address = volume->offset + block * FLASH_SECTOR_SIZE + off;
  return 0;
}

static int flash_read(const struct lfs_config* cfg, lfs_block_t block,
                      lfs_off_t off, void* data, lfs_size_t size) {
  uint32_t address;
  int rc = flash_address(cfg, block, off, size, &address);
  if (rc != 0) return rc;
  return bk_flash_read_bytes(address, data, size) == BK_OK ? 0 : LFS_ERR_IO;
}

static int restore_flash_protection(void) {
  if (!s_protection_pending) return 0;
  if (bk_flash_set_protect_type(s_protection) != BK_OK) return LFS_ERR_IO;
  s_protection_pending = false;
  return 0;
}

static int flash_modify(const struct lfs_config* cfg, lfs_block_t block,
                        lfs_off_t off, const void* data, lfs_size_t size) {
  uint32_t address;
  int rc = flash_address(cfg, block, off, size, &address);
  if (rc != 0) return rc;
  /* Retain the original protection across a failed restoration. */
  if (restore_flash_protection() != 0) return LFS_ERR_IO;
  s_protection = bk_flash_get_protect_type();
  s_protection_pending = true;
  if (bk_flash_set_protect_type(FLASH_PROTECT_NONE) != BK_OK) {
    (void)restore_flash_protection();
    return LFS_ERR_IO;
  }
  rc = data == NULL ? bk_flash_erase_sector(address)
                    : bk_flash_write_bytes(address, data, size);
  const int restored = restore_flash_protection();
  return rc == BK_OK && restored == 0 ? 0 : LFS_ERR_IO;
}

static int flash_erase(const struct lfs_config* cfg, lfs_block_t block) {
  return flash_modify(cfg, block, 0u, NULL, FLASH_SECTOR_SIZE);
}

static int flash_sync(const struct lfs_config* cfg) {
  (void)cfg;
  /* The SDK programs and erases synchronously. */
  return 0;
}

#ifdef CONFIG_LFS_THREADSAFE
static int volume_lock(const struct lfs_config* cfg) {
  (void)cfg;
  /* The caller serializes this filesystem, including all file handles. */
  return 0;
}
#endif

static int volume_result(int rc) {
  switch (rc) {
    case 0:
      return H2_PAL_OK;
    case LFS_ERR_NOENT:
      return H2_PAL_ERR_NOT_FOUND;
    case LFS_ERR_NOSPC:
    case LFS_ERR_FBIG:
      return H2_PAL_ERR_NO_SPACE;
    case LFS_ERR_NOMEM:
      return H2_PAL_ERR_NO_MEMORY;
    case LFS_ERR_INVAL:
      return H2_PAL_ERR_INVALID_ARG;
    case LFS_ERR_CORRUPT:
      return H2_PAL_ERR_FORMAT;
    default:
      return H2_PAL_ERR_IO;
  }
}

static int format_erased_volume(void) {
  uint8_t bytes[256];
  for (lfs_block_t block = 0; block < s_config.block_count; ++block) {
    for (lfs_off_t offset = 0; offset < FLASH_SECTOR_SIZE;
         offset += sizeof(bytes)) {
      int rc = flash_read(&s_config, block, offset, bytes, sizeof(bytes));
      if (rc != 0) return rc;
      for (size_t i = 0; i < sizeof(bytes); ++i) {
        if (bytes[i] != 0xffu) return LFS_ERR_CORRUPT;
      }
    }
  }
  /* Unrecognized nonempty data requires an explicit recovery operation. */
  return lfs_format(&s_lfs, &s_config);
}

static int mount_volume(void) {
  if (s_mounted) return H2_PAL_OK;
  int rc = lfs_mount(&s_lfs, &s_config);
  if (rc == LFS_ERR_CORRUPT && s_volume.format_if_blank) {
    rc = format_erased_volume();
    if (rc == 0) rc = lfs_mount(&s_lfs, &s_config);
  }
  s_mounted = rc == 0;
  return volume_result(rc);
}

static bool is_volume_path(const char* path) {
  return s_mount_len != 0u &&
         strncmp(path, s_volume.mount_path, s_mount_len) == 0 &&
         (path[s_mount_len] == '\0' || path[s_mount_len] == '/');
}

static const char* volume_name(const char* path) {
  if (path[s_mount_len] == '\0') return "/";
  const char* name = path + s_mount_len + 1u;
  if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
      strchr(name, '/') != NULL)
    return NULL;
  return name;
}

static int volume_prepare(void* user, const char* path) {
  (void)user;
  return is_volume_path(path) ? mount_volume()
                              : h2_pal_fs_prepare(&s_volume.fallback, path);
}

static int volume_mkdir(void* user, const char* path) {
  (void)user;
  if (!is_volume_path(path)) return h2_pal_fs_mkdir(&s_volume.fallback, path);
  return path[s_mount_len] == '\0' ? mount_volume() : H2_PAL_ERR_UNSUPPORTED;
}

static int volume_open(void* user, const char* path, h2_pal_fs_open_mode_t mode,
                       h2_pal_fs_file_t** out) {
  (void)user;
  if (!is_volume_path(path))
    return h2_pal_fs_open(&s_volume.fallback, path, mode, out);
  *out = NULL;
  const char* name = volume_name(path);
  if (name == NULL || strcmp(name, "/") == 0) return H2_PAL_ERR_INVALID_ARG;
  if (mode != H2_PAL_FS_OPEN_READ && mode != H2_PAL_FS_OPEN_WRITE_TRUNCATE)
    return H2_PAL_ERR_INVALID_ARG;
  if (s_open) return H2_PAL_ERR_BUSY;
  int rc = mount_volume();
  if (rc != H2_PAL_OK) return rc;
  const int flags = mode == H2_PAL_FS_OPEN_READ
                        ? LFS_O_RDONLY
                        : LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC;
  rc = volume_result(lfs_file_open(&s_lfs, &s_file, name, flags));
  if (rc == H2_PAL_OK) {
    s_open = true;
    *out = (h2_pal_fs_file_t*)&s_file;
  }
  return rc;
}

static bool volume_handle(const h2_pal_fs_file_t* file) {
  return file == (const h2_pal_fs_file_t*)&s_file;
}

static int volume_read(void* user, h2_pal_fs_file_t* file, void* data,
                       size_t len, size_t* out) {
  (void)user;
  if (!volume_handle(file))
    return h2_pal_fs_read(&s_volume.fallback, file, data, len, out);
  *out = 0u;
  if (!s_open || len > INT32_MAX) return H2_PAL_ERR_INVALID_ARG;
  const lfs_ssize_t rc = lfs_file_read(&s_lfs, &s_file, data, (lfs_size_t)len);
  if (rc < 0) return volume_result(rc);
  *out = (size_t)rc;
  return H2_PAL_OK;
}

static int volume_write(void* user, h2_pal_fs_file_t* file, const void* data,
                        size_t len, size_t* out) {
  (void)user;
  if (!volume_handle(file))
    return h2_pal_fs_write(&s_volume.fallback, file, data, len, out);
  *out = 0u;
  if (!s_open || len > INT32_MAX) return H2_PAL_ERR_INVALID_ARG;
  const lfs_ssize_t rc = lfs_file_write(&s_lfs, &s_file, data, (lfs_size_t)len);
  if (rc < 0) return volume_result(rc);
  *out = (size_t)rc;
  return H2_PAL_OK;
}

static int volume_seek(void* user, h2_pal_fs_file_t* file, uint64_t pos) {
  (void)user;
  if (!volume_handle(file))
    return h2_pal_fs_seek(&s_volume.fallback, file, pos);
  if (!s_open || pos > INT32_MAX) return H2_PAL_ERR_INVALID_ARG;
  const lfs_soff_t rc =
      lfs_file_seek(&s_lfs, &s_file, (lfs_soff_t)pos, LFS_SEEK_SET);
  return rc < 0 ? volume_result(rc) : H2_PAL_OK;
}

static int volume_sync(void* user, h2_pal_fs_file_t* file) {
  (void)user;
  if (!volume_handle(file)) return h2_pal_fs_sync(&s_volume.fallback, file);
  return s_open ? volume_result(lfs_file_sync(&s_lfs, &s_file))
                : H2_PAL_ERR_INVALID_STATE;
}

static int volume_close(void* user, h2_pal_fs_file_t* file) {
  (void)user;
  if (!volume_handle(file)) return h2_pal_fs_close(&s_volume.fallback, file);
  if (!s_open) return H2_PAL_ERR_INVALID_STATE;
  int rc = lfs_file_close(&s_lfs, &s_file);
  s_open = false;
  return volume_result(rc);
}

static int volume_stat(void* user, const char* path, h2_pal_fs_stat_t* out) {
  (void)user;
  if (!is_volume_path(path))
    return h2_pal_fs_stat(&s_volume.fallback, path, out);
  const char* name = volume_name(path);
  if (name == NULL) return H2_PAL_ERR_INVALID_ARG;
  int rc = mount_volume();
  if (rc != H2_PAL_OK) return rc;
  struct lfs_info info;
  rc = volume_result(lfs_stat(&s_lfs, name, &info));
  if (rc == H2_PAL_OK)
    *out = (h2_pal_fs_stat_t){.size = info.size,
                              .is_dir = info.type == LFS_TYPE_DIR};
  return rc;
}

static int volume_remove(void* user, const char* path) {
  (void)user;
  if (!is_volume_path(path)) return h2_pal_fs_remove(&s_volume.fallback, path);
  const char* name = volume_name(path);
  if (name == NULL || strcmp(name, "/") == 0) return H2_PAL_ERR_INVALID_ARG;
  int rc = mount_volume();
  return rc == H2_PAL_OK ? volume_result(lfs_remove(&s_lfs, name)) : rc;
}

static int volume_rename(void* user, const char* from, const char* to) {
  (void)user;
  const bool volume_from = is_volume_path(from), volume_to = is_volume_path(to);
  if (volume_from != volume_to) return H2_PAL_ERR_INVALID_ARG;
  if (!volume_from) return h2_pal_fs_rename(&s_volume.fallback, from, to);
  from = volume_name(from);
  to = volume_name(to);
  if (from == NULL || to == NULL || strcmp(from, "/") == 0 ||
      strcmp(to, "/") == 0)
    return H2_PAL_ERR_INVALID_ARG;
  int rc = mount_volume();
  return rc == H2_PAL_OK ? volume_result(lfs_rename(&s_lfs, from, to)) : rc;
}

static int volume_clear(void* user, const char* path) {
  (void)user;
  return is_volume_path(path) ? H2_PAL_ERR_UNSUPPORTED
                              : h2_pal_fs_clear(&s_volume.fallback, path);
}

static const h2_pal_fs_vtable_t volume_fs = {
    .mkdir = volume_mkdir,
    .open = volume_open,
    .read = volume_read,
    .seek = volume_seek,
    .write = volume_write,
    .sync = volume_sync,
    .close = volume_close,
    .stat = volume_stat,
    .clear = volume_clear,
    .remove = volume_remove,
    .rename = volume_rename,
    .prepare = volume_prepare,
};
#endif

int h2_bk_platform_flash_fs_init(const h2_bk_flash_fs_config_t* config,
                                 h2_pal_fs_api_t* fs) {
#if H2_BK_FLASH_FS_ENABLED
  if (config == NULL || fs == NULL || config->mount_path == NULL ||
      config->mount_path[0] != '/' || config->mount_path[1] == '\0' ||
      strchr(config->mount_path + 1, '/') != NULL || config->offset == 0u ||
      config->offset >= FLASH_ADDRESS_LIMIT ||
      config->size > FLASH_ADDRESS_LIMIT - config->offset ||
      config->offset % FLASH_SECTOR_SIZE != 0u ||
      config->size % FLASH_SECTOR_SIZE != 0u ||
      config->size < 2u * FLASH_SECTOR_SIZE)
    return H2_PAL_ERR_INVALID_ARG;
  if (s_volume.size != 0u) {
    if (s_volume.offset != config->offset || s_volume.size != config->size ||
        strcmp(s_volume.mount_path, config->mount_path) != 0 ||
        s_volume.format_if_blank != config->format_if_blank ||
        s_volume.fallback.vtable != config->fallback.vtable ||
        s_volume.fallback.user != config->fallback.user)
      return H2_PAL_ERR_INVALID_STATE;
  } else {
    s_volume = *config;
    s_mount_len = strlen(s_volume.mount_path);
    s_config = (struct lfs_config){
        .context = &s_volume,
        .read = flash_read,
        .prog = flash_modify,
        .erase = flash_erase,
        .sync = flash_sync,
        .read_size = 256u,
        .prog_size = 256u,
        .block_size = FLASH_SECTOR_SIZE,
        .block_count = s_volume.size / FLASH_SECTOR_SIZE,
        .block_cycles = 500,
        .cache_size = 2048u,
        .lookahead_size = 64u,
#ifdef CONFIG_LFS_THREADSAFE
        .lock = volume_lock,
        .unlock = volume_lock,
#endif
    };
  }
  *fs = (h2_pal_fs_api_t){.vtable = &volume_fs};
  return H2_PAL_OK;
#else
  (void)config;
  (void)fs;
  return H2_PAL_ERR_UNSUPPORTED;
#endif
}

int h2_bk_platform_flash_fs_deinit(void) {
#if H2_BK_FLASH_FS_ENABLED
  if (s_open) return H2_PAL_ERR_BUSY;
  if (restore_flash_protection() != 0) return H2_PAL_ERR_IO;
  if (s_mounted) {
    int rc = volume_result(lfs_unmount(&s_lfs));
    if (rc != H2_PAL_OK) return rc;
    s_mounted = false;
  }
  s_volume = (h2_bk_flash_fs_config_t){0};
  s_mount_len = 0u;
  return H2_PAL_OK;
#else
  return H2_PAL_ERR_UNSUPPORTED;
#endif
}
