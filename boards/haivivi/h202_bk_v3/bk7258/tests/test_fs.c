#include "h2_bk7258_board.h"
#include "h2_bk_platform_storage.h"
#include "h2_h202_board_test_sdk.h"
#include "h2_h202_board_config.h"

#include <assert.h>
#include <string.h>

static int level = 1;
static const h2_bk_sd_fs_config_t* sd_config;
static struct {
  unsigned mounts, releases;
  int mount_result;
  bool remove_after_mount;
} probe;

int bk_gpio_get_input(gpio_id_t pin) {
  assert(pin == H2_H202_SD_DETECT_GPIO);
  return level;
}
int gpio_sdio_sel(int mode) {
  assert(mode == GPIO_SDIO_MAP_MODE1);
  return H2_PAL_OK;
}
int h2_bk_platform_sd_fs_init(const h2_bk_sd_fs_config_t* config,
                              h2_pal_fs_api_t* fs) {
  assert(fs != NULL && config != NULL);
  sd_config = config;
  *fs = (h2_pal_fs_api_t){0};
  return H2_PAL_OK;
}
int h2_bk_platform_sd_fs_factory_mount(const char* path) {
  assert(!strcmp(path, "/mfg-sd") && sd_config->card_present());
  ++probe.mounts;
  return probe.mount_result;
}
void h2_bk_platform_sd_fs_release(void) {
  ++probe.releases;
  if (probe.remove_after_mount) level = 1;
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
  assert(probe.mounts == 1u && probe.releases == 1u);

  memset(&probe, 0, sizeof(probe));
  probe.mount_result = H2_PAL_ERR_IO;
  assert(h2_bk7258_board_sd_check() == H2_PAL_ERR_IO);
  assert(probe.mounts == 1u && probe.releases == 1u);

  memset(&probe, 0, sizeof(probe));
  probe.remove_after_mount = true;
  assert(h2_bk7258_board_sd_check() == H2_PAL_OK);
  assert(!h2_bk7258_board_sd_present());
  assert(probe.mounts == 1u && probe.releases == 1u);
  assert(h2_bk7258_board_fs_deinit() == H2_PAL_OK && probe.releases == 2u);
  return 0;
}
