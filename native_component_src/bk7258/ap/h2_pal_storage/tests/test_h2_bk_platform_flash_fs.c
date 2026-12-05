#include "h2_bk_platform_storage.h"
#include "h2_bk_flash_fs_test_sdk.h"

#include <assert.h>
#include <string.h>

#define TEST_OFFSET 0x561000u
#define TEST_VOLUME_BYTES (2040u * 1024u)
#define SECTOR 4096u
#define BUSINESS_PACKAGE_BYTES 1909190u
static const char temporary[] = "/staged/update.tar.zlib.tmp";
static const char published[] = "/staged/update.tar.zlib";
static uint8_t flash[TEST_VOLUME_BYTES];
static flash_protect_type_t protection = FLASH_PROTECT_ALL;
static unsigned erases, sd_mounts;
static bool fail_read;
static bool fail_restore;

flash_protect_type_t bk_flash_get_protect_type(void) { return protection; }
int bk_flash_set_protect_type(flash_protect_type_t value) {
  if (fail_restore && value == FLASH_PROTECT_ALL) return -1;
  protection = value;
  return BK_OK;
}

static size_t offset(uint32_t address, uint32_t len) {
  assert(address >= TEST_OFFSET);
  const size_t begin = address - TEST_OFFSET;
  assert(begin <= sizeof(flash) && len <= sizeof(flash) - begin);
  return begin;
}

int bk_flash_read_bytes(uint32_t address, uint8_t* data, uint32_t len) {
  if (fail_read) return -1;
  memcpy(data, flash + offset(address, len), len);
  return BK_OK;
}

int bk_flash_write_bytes(uint32_t address, const uint8_t* data, uint32_t len) {
  assert(protection == FLASH_PROTECT_NONE);
  uint8_t* dst = flash + offset(address, len);
  for (uint32_t i = 0; i < len; ++i) {
    assert((dst[i] & data[i]) == data[i]);
    dst[i] &= data[i];
  }
  return BK_OK;
}

int bk_flash_erase_sector(uint32_t address) {
  assert(protection == FLASH_PROTECT_NONE && address % SECTOR == 0u);
  memset(flash + offset(address, SECTOR), 0xff, SECTOR);
  ++erases;
  return BK_OK;
}

static int sd_prepare(void* user, const char* path) {
  (void)user;
  assert(strcmp(path, "/data") == 0);
  ++sd_mounts;
  return H2_PAL_ERR_NOT_FOUND;
}

static const h2_pal_fs_vtable_t fallback_fs = {.prepare = sd_prepare};

int main(void) {
  h2_pal_fs_api_t fs;
  h2_pal_fs_file_t* file;
  h2_pal_fs_stat_t stat = {0};
  uint8_t block[1024];
  size_t count;

  h2_bk_flash_fs_config_t config = {
      .offset = TEST_OFFSET,
      .size = TEST_VOLUME_BYTES + 1u,
      .mount_path = "/staged",
      .fallback = {.vtable = &fallback_fs},
      .format_if_blank = true,
  };
  assert(h2_bk_platform_flash_fs_init(&config, &fs) == H2_PAL_ERR_INVALID_ARG);
  --config.size;
  assert(h2_bk_platform_flash_fs_init(&config, &fs) == H2_PAL_OK);
  assert(h2_bk_platform_flash_fs_init(&config, &fs) == H2_PAL_OK);
  config.mount_path = "/different";
  assert(h2_bk_platform_flash_fs_init(&config, &fs) ==
         H2_PAL_ERR_INVALID_STATE);
  config.mount_path = "/staged";
  memset(flash, 0xff, sizeof(flash));
  flash[sizeof(flash) - 1] = 0x42;
  assert(h2_pal_fs_prepare(&fs, "/staged") == H2_PAL_ERR_FORMAT);
  assert(erases == 0 && flash[sizeof(flash) - 1] == 0x42);
  fail_read = true;
  assert(h2_pal_fs_prepare(&fs, "/staged") == H2_PAL_ERR_IO && erases == 0);
  fail_read = false;
  memset(flash, 0xff, sizeof(flash));
  assert(h2_pal_fs_prepare(&fs, "/staged") == H2_PAL_OK && sd_mounts == 0);
  assert(h2_pal_fs_prepare(&fs, "/data") == H2_PAL_ERR_NOT_FOUND);
  assert(h2_pal_fs_open(&fs, temporary, H2_PAL_FS_OPEN_WRITE_TRUNCATE, &file) ==
         H2_PAL_OK);
  memset(block, 0x57, sizeof(block));
  for (size_t left = BUSINESS_PACKAGE_BYTES; left;) {
    size_t take = left < sizeof(block) ? left : sizeof(block);
    assert(h2_pal_fs_write(&fs, file, block, take, &count) == H2_PAL_OK);
    assert(count == take);
    left -= take;
  }
  assert(h2_pal_fs_sync(&fs, file) == H2_PAL_OK);
  assert(h2_pal_fs_close(&fs, file) == H2_PAL_OK);
  assert(h2_pal_fs_rename(&fs, temporary, published) == H2_PAL_OK);
  assert(protection == FLASH_PROTECT_ALL);
  assert(h2_bk_platform_flash_fs_deinit() == H2_PAL_OK);
  assert(h2_bk_platform_flash_fs_init(&config, &fs) == H2_PAL_OK);
  assert(h2_pal_fs_stat(&fs, temporary, &stat) == H2_PAL_ERR_NOT_FOUND);
  assert(h2_pal_fs_stat(&fs, published, &stat) == H2_PAL_OK);
  assert(stat.size == BUSINESS_PACKAGE_BYTES && !stat.is_dir);
  assert(h2_pal_fs_open(&fs, published, H2_PAL_FS_OPEN_READ, &file) ==
         H2_PAL_OK);
  assert(h2_pal_fs_seek(&fs, file, BUSINESS_PACKAGE_BYTES - sizeof(block)) ==
         H2_PAL_OK);
  memset(block, 0, sizeof(block));
  assert(h2_pal_fs_read(&fs, file, block, sizeof(block), &count) == H2_PAL_OK);
  assert(count == sizeof(block));
  for (size_t i = 0; i < count; ++i) assert(block[i] == 0x57);
  assert(h2_pal_fs_close(&fs, file) == H2_PAL_OK);
  fail_restore = true;
  assert(h2_pal_fs_remove(&fs, published) == H2_PAL_ERR_IO);
  assert(protection == FLASH_PROTECT_NONE);
  assert(h2_bk_platform_flash_fs_deinit() == H2_PAL_ERR_IO);
  fail_restore = false;
  assert(h2_bk_platform_flash_fs_deinit() == H2_PAL_OK);
  assert(protection == FLASH_PROTECT_ALL);
  return 0;
}
