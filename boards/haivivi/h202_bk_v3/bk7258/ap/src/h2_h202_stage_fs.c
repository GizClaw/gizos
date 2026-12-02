#include "h2_bk7258_board.h"
#include "h2_bk_platform_storage.h"

#include "driver/flash_partition.h"

int h2_h202_board_stage_fs_init(h2_pal_fs_api_t* fs, const char* mount_path) {
#ifdef BK_PARTITION_H2_STAGE
  if (fs == NULL || mount_path == NULL) return H2_PAL_ERR_INVALID_ARG;
  const bk_logic_partition_t* stage =
      bk_flash_partition_get_info(BK_PARTITION_H2_STAGE);
  if (stage == NULL ||
      stage->partition_start_addr != CONFIG_H2_STAGE_PARTITION_OFFSET ||
      stage->partition_length != CONFIG_H2_STAGE_PARTITION_SIZE)
    return H2_PAL_ERR_INVALID_STATE;
  h2_bk_flash_fs_config_t config = {
      .offset = stage->partition_start_addr,
      .size = stage->partition_length,
      .mount_path = mount_path,
      .format_if_blank = true,
  };
  /* Existing board TF card wiring supplies the other mount points. */
  int rc = h2_bk7258_board_fs_init(&config.fallback);
  if (rc != H2_PAL_OK) return rc;
  return h2_bk_platform_flash_fs_init(&config, fs);
#else
  (void)fs;
  (void)mount_path;
  return H2_PAL_ERR_UNSUPPORTED;
#endif
}

int h2_h202_board_stage_fs_deinit(void) {
  const int rc = h2_bk_platform_flash_fs_deinit();
  return rc == H2_PAL_OK ? h2_bk7258_board_fs_deinit() : rc;
}
