#include "h2_bk7258_board.h"
#include "h2_bk_platform_storage.h"
#include "h2_h202_board_test_sdk.h"
#include "h2_h202_board_config.h"

#include <assert.h>
#include <string.h>

static int level = 1;
static const h2_bk_sd_fs_config_t* sd_config;
static struct {
  unsigned mounts, releases, writes, syncs, reads, closes, removes;
  int mount_result;
  bool corrupt, short_write, remove_failure;
  uint8_t bytes[16];
  size_t size;
  int handle;
} probe;

int bk_gpio_get_input(gpio_id_t pin) {
  assert(pin == H2_H202_SD_DETECT_GPIO);
  return level;
}
int gpio_sdio_sel(int mode) {
  assert(mode == GPIO_SDIO_MAP_MODE1);
  return H2_PAL_OK;
}
static int open_file(void* user, const char* path, h2_pal_fs_open_mode_t mode,
                     h2_pal_fs_file_t** file) {
  (void)user;
  assert(!strcmp(path, "/mfg-sd/h202.tmp") && probe.handle == 0);
  if (mode == H2_PAL_FS_OPEN_READ) assert(probe.syncs == 1u);
  probe.handle = mode == H2_PAL_FS_OPEN_READ ? 1 : 2;
  *file = (h2_pal_fs_file_t*)&probe.handle;
  return H2_PAL_OK;
}
static int write_file(void* user, h2_pal_fs_file_t* file, const void* data,
                      size_t len, size_t* written) {
  (void)user;
  assert(file == (h2_pal_fs_file_t*)&probe.handle && probe.handle == 2);
  assert(len > 1u && len <= sizeof(probe.bytes));
  ++probe.writes;
  probe.size = probe.short_write ? len - 1u : len;
  memcpy(probe.bytes, data, probe.size);
  *written = probe.size;
  return H2_PAL_OK;
}
static int sync_file(void* user, h2_pal_fs_file_t* file) {
  (void)user;
  assert(file == (h2_pal_fs_file_t*)&probe.handle && probe.handle == 2);
  ++probe.syncs;
  return H2_PAL_OK;
}
static int read_file(void* user, h2_pal_fs_file_t* file, void* data, size_t len,
                     size_t* read) {
  (void)user;
  assert(file == (h2_pal_fs_file_t*)&probe.handle && probe.handle == 1);
  assert(len == probe.size);
  ++probe.reads;
  memcpy(data, probe.bytes, len);
  if (probe.corrupt) ((uint8_t*)data)[0] ^= 1u;
  *read = len;
  return H2_PAL_OK;
}
static int close_file(void* user, h2_pal_fs_file_t* file) {
  (void)user;
  assert(file == (h2_pal_fs_file_t*)&probe.handle && probe.handle != 0);
  ++probe.closes;
  probe.handle = 0;
  return H2_PAL_OK;
}
static int remove_file(void* user, const char* path) {
  (void)user;
  assert(!strcmp(path, "/mfg-sd/h202.tmp") && probe.handle == 0);
  ++probe.removes;
  return probe.remove_failure ? H2_PAL_ERR_IO : H2_PAL_OK;
}
int h2_bk_platform_sd_fs_init(const h2_bk_sd_fs_config_t* config,
                              h2_pal_fs_api_t* fs) {
  assert(fs != NULL && config != NULL);
  sd_config = config;
  static const h2_pal_fs_vtable_t api = {.open = open_file,
                                         .read = read_file,
                                         .write = write_file,
                                         .sync = sync_file,
                                         .close = close_file,
                                         .remove = remove_file};
  *fs = (h2_pal_fs_api_t){.vtable = &api};
  return H2_PAL_OK;
}
int h2_bk_platform_sd_fs_factory_mount(const char* path) {
  assert(!strcmp(path, "/mfg-sd") && sd_config->card_present());
  ++probe.mounts;
  return probe.mount_result;
}
void h2_bk_platform_sd_fs_release(void) {
  assert(probe.handle == 0);
  ++probe.releases;
}

int main(void) {
  h2_pal_fs_api_t fs;
  assert(h2_bk7258_board_fs_init(&fs) == H2_PAL_OK);
  assert(sd_config->select_pins() == H2_PAL_OK);
  assert(!strcmp(sd_config->drive, "1:") && sd_config->mount_count == 3u);
  assert(!strcmp(sd_config->mounts[0].native_path, "1:/h2loader/dl"));
  assert(!strcmp(sd_config->mounts[1].native_path, "1:/h2loader/data"));
  assert(!strcmp(sd_config->mounts[2].native_path, "1:/h2loader/mfg"));
  assert(!h2_bk7258_board_sd_present());
  assert(h2_bk7258_board_sd_check() == H2_PAL_ERR_UNAVAILABLE);
  assert(probe.mounts == 0u && probe.releases == 0u);
  level = 0;
  assert(h2_bk7258_board_sd_present());
  assert(h2_bk7258_board_sd_check() == H2_PAL_OK);
  assert(probe.mounts == 1u && probe.writes == 1u && probe.syncs == 1u &&
         probe.reads == 1u && probe.closes == 2u && probe.removes == 1u &&
         probe.releases == 1u);

  memset(&probe, 0, sizeof(probe));
  probe.mount_result = H2_PAL_ERR_IO;
  assert(h2_bk7258_board_sd_check() == H2_PAL_ERR_IO);
  assert(probe.mounts == 1u && probe.writes == 0u && probe.releases == 1u);

  memset(&probe, 0, sizeof(probe));
  probe.short_write = true;
  assert(h2_bk7258_board_sd_check() == H2_PAL_ERR_WRITE);
  assert(probe.reads == 0u && probe.closes == 1u && probe.removes == 1u &&
         probe.releases == 1u);

  memset(&probe, 0, sizeof(probe));
  probe.corrupt = true;
  assert(h2_bk7258_board_sd_check() == H2_PAL_ERR_IO);
  assert(probe.reads == 1u && probe.closes == 2u && probe.removes == 1u &&
         probe.releases == 1u);

  memset(&probe, 0, sizeof(probe));
  probe.remove_failure = true;
  assert(h2_bk7258_board_sd_check() == H2_PAL_ERR_IO);
  assert(probe.removes == 1u && probe.releases == 1u);
  assert(h2_bk7258_board_fs_deinit() == H2_PAL_OK && probe.releases == 2u);
  return 0;
}
