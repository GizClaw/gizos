#include "h2_bk7258_board.h"

#ifdef H2_H202_STAGE_FS_TEST
#include "h2_h202_stage_test_sdk.h"
#else
#include "driver/flash.h"
#include "driver/flash_partition.h"
#endif
#include "lfs.h"

#include <limits.h>
#include <string.h>

#ifdef BK_PARTITION_H2_STAGE
#define STAGE_SECTOR_SIZE 4096u
#define DL_ROOT H2_BK7258_DL_MOUNT_PATH
#define DL_PREFIX DL_ROOT "/"

static struct lfs_config s_config;
static lfs_t s_lfs;
static lfs_file_t s_file;
static h2_pal_fs_api_t s_sd;
static bool s_mounted;
static bool s_open;

static int stage_flash_address(const struct lfs_config* cfg, lfs_block_t block,
                               lfs_off_t off, lfs_size_t size,
                               uint32_t* address) {
  const bk_logic_partition_t* part = cfg->context;
  if (block >= cfg->block_count || off > STAGE_SECTOR_SIZE ||
      size > STAGE_SECTOR_SIZE - off)
    return LFS_ERR_INVAL;
  *address = part->partition_start_addr + block * STAGE_SECTOR_SIZE + off;
  return 0;
}

static int flash_read(const struct lfs_config* cfg, lfs_block_t block,
                      lfs_off_t off, void* data, lfs_size_t size) {
  uint32_t address;
  int rc = stage_flash_address(cfg, block, off, size, &address);
  if (rc != 0) return rc;
  return bk_flash_read_bytes(address, data, size) == BK_OK ? 0 : LFS_ERR_IO;
}

static int flash_modify(const struct lfs_config* cfg, lfs_block_t block,
                        lfs_off_t off, const void* data, lfs_size_t size) {
  uint32_t address;
  int rc = stage_flash_address(cfg, block, off, size, &address);
  if (rc != 0) return rc;
  const flash_protect_type_t previous = bk_flash_get_protect_type();
  if (bk_flash_set_protect_type(FLASH_PROTECT_NONE) != BK_OK) return LFS_ERR_IO;
  rc = data == NULL ? bk_flash_erase_sector(address)
                    : bk_flash_write_bytes(address, data, size);
  const int restored = bk_flash_set_protect_type(previous);
  return rc == BK_OK && restored == BK_OK ? 0 : LFS_ERR_IO;
}

static int flash_erase(const struct lfs_config* cfg, lfs_block_t block) {
  return flash_modify(cfg, block, 0u, NULL, STAGE_SECTOR_SIZE);
}

static int flash_sync(const struct lfs_config* cfg) {
  (void)cfg;
  /* The SDK programs and erases synchronously. */
  return 0;
}

#ifdef CONFIG_LFS_THREADSAFE
static int stage_lock(const struct lfs_config* cfg) {
  (void)cfg;
  /* All /dl operations are serialized by the Loader operation owner. */
  return 0;
}
#endif

static int stage_result(int rc) {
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

static int format_erased_stage(void) {
  uint8_t bytes[256];
  for (lfs_block_t block = 0; block < s_config.block_count; ++block) {
    for (lfs_off_t offset = 0; offset < STAGE_SECTOR_SIZE;
         offset += sizeof(bytes)) {
      int rc = flash_read(&s_config, block, offset, bytes, sizeof(bytes));
      if (rc != 0) return rc;
      for (size_t i = 0; i < sizeof(bytes); ++i) {
        if (bytes[i] != 0xffu) return LFS_ERR_CORRUPT;
      }
    }
  }
  /* In particular, never format an old-layout App that occupies this range. */
  return lfs_format(&s_lfs, &s_config);
}

static int mount_stage(void) {
  if (s_mounted) return H2_PAL_OK;
  int rc = lfs_mount(&s_lfs, &s_config);
  if (rc == LFS_ERR_CORRUPT) {
    rc = format_erased_stage();
    if (rc == 0) rc = lfs_mount(&s_lfs, &s_config);
  }
  s_mounted = rc == 0;
  return stage_result(rc);
}

static bool is_stage_path(const char* path) {
  return strcmp(path, DL_ROOT) == 0 ||
         strncmp(path, DL_PREFIX, sizeof(DL_PREFIX) - 1u) == 0;
}

static const char* stage_name(const char* path) {
  if (strcmp(path, DL_ROOT) == 0) return "/";
  const char* name = path + sizeof(DL_PREFIX) - 1u;
  if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
      strchr(name, '/') != NULL)
    return NULL;
  return name;
}

static int stage_prepare(void* user, const char* path) {
  (void)user;
  return is_stage_path(path) ? mount_stage() : h2_pal_fs_prepare(&s_sd, path);
}

static int stage_mkdir(void* user, const char* path) {
  (void)user;
  if (!is_stage_path(path)) return h2_pal_fs_mkdir(&s_sd, path);
  return strcmp(path, DL_ROOT) == 0 ? mount_stage() : H2_PAL_ERR_UNSUPPORTED;
}

static int stage_open(void* user, const char* path, h2_pal_fs_open_mode_t mode,
                      h2_pal_fs_file_t** out) {
  (void)user;
  if (!is_stage_path(path)) return h2_pal_fs_open(&s_sd, path, mode, out);
  *out = NULL;
  const char* name = stage_name(path);
  if (name == NULL || strcmp(name, "/") == 0) return H2_PAL_ERR_INVALID_ARG;
  if (mode != H2_PAL_FS_OPEN_READ && mode != H2_PAL_FS_OPEN_WRITE_TRUNCATE)
    return H2_PAL_ERR_INVALID_ARG;
  if (s_open) return H2_PAL_ERR_BUSY;
  int rc = mount_stage();
  if (rc != H2_PAL_OK) return rc;
  const int flags = mode == H2_PAL_FS_OPEN_READ
                        ? LFS_O_RDONLY
                        : LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC;
  rc = stage_result(lfs_file_open(&s_lfs, &s_file, name, flags));
  if (rc == H2_PAL_OK) {
    s_open = true;
    *out = (h2_pal_fs_file_t*)&s_file;
  }
  return rc;
}

static bool stage_handle(const h2_pal_fs_file_t* file) {
  return file == (const h2_pal_fs_file_t*)&s_file;
}

static int stage_read(void* user, h2_pal_fs_file_t* file, void* data,
                      size_t len, size_t* out) {
  (void)user;
  if (!stage_handle(file)) return h2_pal_fs_read(&s_sd, file, data, len, out);
  *out = 0u;
  if (!s_open || len > INT32_MAX) return H2_PAL_ERR_INVALID_ARG;
  const lfs_ssize_t rc = lfs_file_read(&s_lfs, &s_file, data, (lfs_size_t)len);
  if (rc < 0) return stage_result(rc);
  *out = (size_t)rc;
  return H2_PAL_OK;
}

static int stage_write(void* user, h2_pal_fs_file_t* file, const void* data,
                       size_t len, size_t* out) {
  (void)user;
  if (!stage_handle(file)) return h2_pal_fs_write(&s_sd, file, data, len, out);
  *out = 0u;
  if (!s_open || len > INT32_MAX) return H2_PAL_ERR_INVALID_ARG;
  const lfs_ssize_t rc = lfs_file_write(&s_lfs, &s_file, data, (lfs_size_t)len);
  if (rc < 0) return stage_result(rc);
  *out = (size_t)rc;
  return H2_PAL_OK;
}

static int stage_seek(void* user, h2_pal_fs_file_t* file, uint64_t pos) {
  (void)user;
  if (!stage_handle(file)) return h2_pal_fs_seek(&s_sd, file, pos);
  if (!s_open || pos > INT32_MAX) return H2_PAL_ERR_INVALID_ARG;
  const lfs_soff_t rc =
      lfs_file_seek(&s_lfs, &s_file, (lfs_soff_t)pos, LFS_SEEK_SET);
  return rc < 0 ? stage_result(rc) : H2_PAL_OK;
}

static int stage_sync(void* user, h2_pal_fs_file_t* file) {
  (void)user;
  if (!stage_handle(file)) return h2_pal_fs_sync(&s_sd, file);
  return s_open ? stage_result(lfs_file_sync(&s_lfs, &s_file))
                : H2_PAL_ERR_INVALID_STATE;
}

static int stage_close(void* user, h2_pal_fs_file_t* file) {
  (void)user;
  if (!stage_handle(file)) return h2_pal_fs_close(&s_sd, file);
  if (!s_open) return H2_PAL_ERR_INVALID_STATE;
  int rc = lfs_file_close(&s_lfs, &s_file);
  s_open = false;
  return stage_result(rc);
}

static int stage_stat(void* user, const char* path, h2_pal_fs_stat_t* out) {
  (void)user;
  if (!is_stage_path(path)) return h2_pal_fs_stat(&s_sd, path, out);
  const char* name = stage_name(path);
  if (name == NULL) return H2_PAL_ERR_INVALID_ARG;
  int rc = mount_stage();
  if (rc != H2_PAL_OK) return rc;
  struct lfs_info info;
  rc = stage_result(lfs_stat(&s_lfs, name, &info));
  if (rc == H2_PAL_OK)
    *out = (h2_pal_fs_stat_t){.size = info.size,
                              .is_dir = info.type == LFS_TYPE_DIR};
  return rc;
}

static int stage_remove(void* user, const char* path) {
  (void)user;
  if (!is_stage_path(path)) return h2_pal_fs_remove(&s_sd, path);
  const char* name = stage_name(path);
  if (name == NULL || strcmp(name, "/") == 0) return H2_PAL_ERR_INVALID_ARG;
  int rc = mount_stage();
  return rc == H2_PAL_OK ? stage_result(lfs_remove(&s_lfs, name)) : rc;
}

static int stage_rename(void* user, const char* from, const char* to) {
  (void)user;
  const bool stage_from = is_stage_path(from), stage_to = is_stage_path(to);
  if (stage_from != stage_to) return H2_PAL_ERR_INVALID_ARG;
  if (!stage_from) return h2_pal_fs_rename(&s_sd, from, to);
  from = stage_name(from);
  to = stage_name(to);
  if (from == NULL || to == NULL || strcmp(from, "/") == 0 ||
      strcmp(to, "/") == 0)
    return H2_PAL_ERR_INVALID_ARG;
  int rc = mount_stage();
  return rc == H2_PAL_OK ? stage_result(lfs_rename(&s_lfs, from, to)) : rc;
}

static int stage_clear(void* user, const char* path) {
  (void)user;
  return is_stage_path(path) ? H2_PAL_ERR_UNSUPPORTED
                             : h2_pal_fs_clear(&s_sd, path);
}

static const h2_pal_fs_vtable_t stage_fs = {
    .mkdir = stage_mkdir,
    .open = stage_open,
    .read = stage_read,
    .seek = stage_seek,
    .write = stage_write,
    .sync = stage_sync,
    .close = stage_close,
    .stat = stage_stat,
    .clear = stage_clear,
    .remove = stage_remove,
    .rename = stage_rename,
    .prepare = stage_prepare,
};
#endif

int h2_h202_board_stage_fs_init(h2_pal_fs_api_t* fs) {
#ifdef BK_PARTITION_H2_STAGE
  const bk_logic_partition_t* stage =
      bk_flash_partition_get_info(BK_PARTITION_H2_STAGE);
  if (fs == NULL) return H2_PAL_ERR_INVALID_ARG;
  if (stage == NULL ||
      stage->partition_start_addr != CONFIG_H2_STAGE_PARTITION_OFFSET ||
      stage->partition_length != CONFIG_H2_STAGE_PARTITION_SIZE ||
      stage->partition_start_addr % STAGE_SECTOR_SIZE != 0u ||
      stage->partition_length % STAGE_SECTOR_SIZE != 0u ||
      stage->partition_length < 2u * STAGE_SECTOR_SIZE ||
      stage->partition_start_addr > UINT32_MAX - stage->partition_length)
    return H2_PAL_ERR_INVALID_STATE;
  if (!s_mounted) {
    int rc = h2_bk7258_board_fs_init(&s_sd);
    if (rc != H2_PAL_OK) return rc;
    s_config = (struct lfs_config){
        .context = (void*)stage,
        .read = flash_read,
        .prog = flash_modify,
        .erase = flash_erase,
        .sync = flash_sync,
        .read_size = 256u,
        .prog_size = 256u,
        .block_size = STAGE_SECTOR_SIZE,
        .block_count = stage->partition_length / STAGE_SECTOR_SIZE,
        .block_cycles = 500,
        .cache_size = 2048u,
        .lookahead_size = 64u,
#ifdef CONFIG_LFS_THREADSAFE
        .lock = stage_lock,
        .unlock = stage_lock,
#endif
    };
  }
  *fs = (h2_pal_fs_api_t){.vtable = &stage_fs};
  return H2_PAL_OK;
#else
  (void)fs;
  return H2_PAL_ERR_UNSUPPORTED;
#endif
}

int h2_h202_board_stage_fs_deinit(void) {
#ifdef BK_PARTITION_H2_STAGE
  if (s_open) return H2_PAL_ERR_BUSY;
  if (s_mounted) {
    int rc = stage_result(lfs_unmount(&s_lfs));
    if (rc != H2_PAL_OK) return rc;
    s_mounted = false;
  }
  return h2_bk7258_board_fs_deinit();
#else
  return H2_PAL_ERR_UNSUPPORTED;
#endif
}
