#include "h2_bk7258_board.h"
#include "h2_bk_platform_storage.h"
#include "h2_h202_board_config.h"

#ifdef H2_H202_HOST_TEST
#include "h2_h202_board_test_sdk.h"
#else
#include "driver/gpio.h"
#include "gpio_driver.h"
#endif

#include <string.h>

#define H2_H202_SD_TEST_MOUNT "/mfg-sd"
#define H2_H202_SD_TEST_FILE H2_H202_SD_TEST_MOUNT "/h202.tmp"

static const h2_bk_sd_mount_t s_mounts[] = {
    {H2_BK7258_DL_MOUNT_PATH, "1:/h2loader/dl"},
    {H2_BK7258_DATA_MOUNT_PATH, "1:/h2loader/data"},
    {H2_H202_SD_TEST_MOUNT, "1:/h2loader/mfg"},
};

static int select_sd_pins(void) {
  return gpio_sdio_sel(GPIO_SDIO_MAP_MODE1) == 0 ? H2_PAL_OK : H2_PAL_ERR_IO;
}

bool h2_bk7258_board_sd_present(void) {
  return bk_gpio_get_input((gpio_id_t)H2_H202_SD_DETECT_GPIO) ==
         H2_H202_SD_DETECT_ACTIVE_LEVEL;
}

int h2_bk7258_board_fs_init(h2_pal_fs_api_t* fs) {
  static const h2_bk_sd_fs_config_t config = {
      .drive = "1:",
      .root = "1:/h2loader",
      .mounts = s_mounts,
      .mount_count = sizeof(s_mounts) / sizeof(s_mounts[0]),
      .select_pins = select_sd_pins,
      .card_present = h2_bk7258_board_sd_present,
  };
  return h2_bk_platform_sd_fs_init(&config, fs);
}

static int probe_card_file(const h2_pal_fs_api_t* fs) {
  static const uint8_t pattern[] = {0x48, 0x32, 0x30, 0x32, 0x55, 0xaa};
  uint8_t readback[sizeof(pattern)];
  h2_pal_fs_file_t* file = NULL;
  size_t count = 0u;
  int rc = h2_pal_fs_open(fs, H2_H202_SD_TEST_FILE,
                          H2_PAL_FS_OPEN_WRITE_TRUNCATE, &file);
  if (rc != H2_PAL_OK) return rc;
  rc = h2_pal_fs_write(fs, file, pattern, sizeof(pattern), &count);
  if (rc == H2_PAL_OK && count != sizeof(pattern)) rc = H2_PAL_ERR_WRITE;
  if (rc == H2_PAL_OK) rc = h2_pal_fs_sync(fs, file);
  int closed = h2_pal_fs_close(fs, file);
  if (rc == H2_PAL_OK) rc = closed;
  if (rc == H2_PAL_OK) {
    rc = h2_pal_fs_open(fs, H2_H202_SD_TEST_FILE, H2_PAL_FS_OPEN_READ, &file);
    if (rc == H2_PAL_OK) {
      rc = h2_pal_fs_read(fs, file, readback, sizeof(readback), &count);
      if (rc == H2_PAL_OK && (count != sizeof(readback) ||
                              memcmp(pattern, readback, sizeof(pattern)) != 0))
        rc = H2_PAL_ERR_IO;
      closed = h2_pal_fs_close(fs, file);
      if (rc == H2_PAL_OK) rc = closed;
    }
  }
  const int removed = h2_pal_fs_remove(fs, H2_H202_SD_TEST_FILE);
  return rc == H2_PAL_OK ? removed : rc;
}

int h2_bk7258_board_sd_check(void) {
  if (!h2_bk7258_board_sd_present()) return H2_PAL_ERR_UNAVAILABLE;
  h2_pal_fs_api_t fs;
  int rc = h2_bk7258_board_fs_init(&fs);
  if (rc != H2_PAL_OK) return rc;
  rc = h2_bk_platform_sd_fs_factory_mount(H2_H202_SD_TEST_MOUNT);
  if (rc == H2_PAL_OK) rc = probe_card_file(&fs);
  h2_bk_platform_sd_fs_release();
  if (!h2_bk7258_board_sd_present()) return H2_PAL_ERR_UNAVAILABLE;
  return rc;
}

int h2_bk7258_board_fs_deinit(void) {
  h2_bk_platform_sd_fs_release();
  return H2_PAL_OK;
}
