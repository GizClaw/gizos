#include "h2_esp_board_private.h"

#include "driver/gpio.h"
#include "esp_flash_spi_init.h"
#include "esp_littlefs.h"
#include "h2_esp_platform_core.h"
#include "h2_esp_platform_safe_call.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

struct esp_flash_t {
  bool attached;
};

static esp_flash_t s_flash;
static const esp_partition_t s_partition = {.size = 16u * 1024u * 1024u};
static bool s_bus_active, s_partition_registered, s_mounted;
static bool s_fail_bus_free;
static unsigned s_bus_initializations, s_bus_free_attempts, s_mounts;
static unsigned s_dl_prepares, s_data_prepares;

esp_err_t gpio_config(const gpio_config_t* config) {
  assert(config->mode == GPIO_MODE_DISABLE);
  return ESP_OK;
}

esp_err_t spi_bus_initialize(spi_host_device_t host,
                             const spi_bus_config_t* config,
                             spi_common_dma_t dma) {
  assert(host == SPI3_HOST && config != NULL && dma == SPI_DMA_CH_AUTO);
  if (s_bus_active) return ESP_ERR_INVALID_STATE;
  s_bus_active = true;
  ++s_bus_initializations;
  return ESP_OK;
}

esp_err_t spi_bus_free(spi_host_device_t host) {
  assert(host == SPI3_HOST && s_bus_active);
  assert(!s_flash.attached && !s_partition_registered && !s_mounted);
  ++s_bus_free_attempts;
  if (s_fail_bus_free) return ESP_ERR_INVALID_STATE;
  s_bus_active = false;
  return ESP_OK;
}

esp_err_t spi_bus_add_flash_device(
    esp_flash_t** out_chip, const esp_flash_spi_device_config_t* config) {
  assert(config->host_id == SPI3_HOST && s_bus_active && !s_flash.attached);
  s_flash.attached = true;
  *out_chip = &s_flash;
  return ESP_OK;
}

esp_err_t spi_bus_remove_flash_device(esp_flash_t* chip) {
  assert(chip == &s_flash && s_flash.attached && !s_partition_registered);
  s_flash.attached = false;
  return ESP_OK;
}

esp_err_t esp_flash_init(esp_flash_t* chip) {
  assert(chip == &s_flash && s_flash.attached);
  return ESP_OK;
}

esp_err_t esp_flash_read_id(esp_flash_t* chip, uint32_t* out_id) {
  assert(chip == &s_flash && s_flash.attached);
  *out_id = 0x123456u;
  return ESP_OK;
}

esp_err_t esp_flash_get_size(esp_flash_t* chip, uint32_t* out_size) {
  assert(chip == &s_flash && s_flash.attached);
  *out_size = (uint32_t)s_partition.size;
  return ESP_OK;
}

esp_err_t esp_partition_register_external(
    esp_flash_t* chip, size_t offset, size_t size, const char* label,
    esp_partition_type_t type, esp_partition_subtype_t subtype,
    const esp_partition_t** out_partition) {
  assert(chip == &s_flash && s_flash.attached && !s_partition_registered);
  assert(offset == 0u && size == s_partition.size);
  assert(strcmp(label, "h2ext") == 0 && type == ESP_PARTITION_TYPE_DATA &&
         subtype == ESP_PARTITION_SUBTYPE_DATA_LITTLEFS);
  s_partition_registered = true;
  *out_partition = &s_partition;
  return ESP_OK;
}

esp_err_t esp_partition_deregister_external(const esp_partition_t* partition) {
  assert(partition == &s_partition && s_partition_registered && !s_mounted);
  s_partition_registered = false;
  return ESP_OK;
}

esp_err_t esp_vfs_littlefs_register(const esp_vfs_littlefs_conf_t* config) {
  assert(config->partition == &s_partition && s_partition_registered &&
         !s_mounted && !config->dont_mount && !config->format_if_mount_failed);
  assert(strcmp(config->base_path, H2_ESP_BOARD_FS_BASE_PATH) == 0);
  s_mounted = true;
  ++s_mounts;
  return ESP_OK;
}

esp_err_t esp_vfs_littlefs_unregister_partition(
    const esp_partition_t* partition) {
  assert(partition == &s_partition && s_partition_registered && s_mounted);
  s_mounted = false;
  return ESP_OK;
}

esp_err_t esp_littlefs_partition_info(const esp_partition_t* partition,
                                      size_t* total, size_t* used) {
  assert(partition == &s_partition && s_mounted);
  *total = partition->size;
  *used = 0u;
  return ESP_OK;
}

/* The fixture mounts cleanly and must never probe, erase, or format. */
esp_err_t esp_partition_read(const esp_partition_t* partition, size_t offset,
                             void* output, size_t length) {
  (void)partition;
  (void)offset;
  (void)output;
  (void)length;
  abort();
}

esp_err_t esp_partition_erase_range(const esp_partition_t* partition,
                                    size_t offset, size_t length) {
  (void)partition;
  (void)offset;
  (void)length;
  abort();
}

esp_err_t esp_littlefs_format_partition(const esp_partition_t* partition) {
  (void)partition;
  abort();
}

h2_pal_result_t h2_esp_platform_safe_call(
    h2_esp_platform_safe_call_cb_t callback, void* context, size_t context_size,
    size_t stack_depth) {
  assert(context_size != 0u && stack_depth != 0u);
  callback(context);
  return H2_PAL_OK;
}

h2_pal_result_t h2_esp_platform_safe_io_acquire(uint8_t** out_buffer,
                                                size_t* out_capacity) {
  static uint8_t scratch[8192];
  *out_buffer = scratch;
  *out_capacity = sizeof(scratch);
  return H2_PAL_OK;
}

void h2_esp_platform_safe_io_release(void) {}

int h2_test_extflash_mkdir(const char* path, mode_t mode) {
  assert(s_mounted && mode == 0775);
  if (strcmp(path, H2_ESP_BOARD_FS_BASE_PATH "/dl") == 0) {
    ++s_dl_prepares;
  } else {
    assert(strcmp(path, H2_ESP_BOARD_FS_BASE_PATH "/data") == 0);
    ++s_data_prepares;
  }
  return 0;
}

int h2_esp_platform_data_partition_subtype(const char* label,
                                           uint8_t* subtype) {
  assert(strcmp(label, H2_ESP_BOARD_FS_PARTITION_LABEL) == 0 &&
         subtype != NULL);
  return H2_PAL_ERR_NOT_FOUND;
}

int h2_esp_platform_littlefs_fs_init(
    h2_pal_fs_api_t* fs, const h2_esp_platform_littlefs_config_t* config) {
  (void)fs;
  (void)config;
  abort();
}

int h2_esp_platform_spiffs_fs_init(
    h2_pal_fs_api_t* fs, const h2_esp_platform_spiffs_config_t* config) {
  (void)fs;
  (void)config;
  abort();
}

int h2_esp_platform_littlefs_fs_deinit(const char* label) {
  assert(strcmp(label, H2_ESP_BOARD_FS_PARTITION_LABEL) == 0);
  return H2_PAL_OK;
}

int h2_esp_platform_spiffs_fs_deinit(const char* label) {
  assert(strcmp(label, H2_ESP_BOARD_FS_PARTITION_LABEL) == 0);
  return H2_PAL_OK;
}

int h2_esp_platform_littlefs_fs_use_base_path(h2_pal_fs_api_t* fs,
                                              const char* path) {
  static const h2_pal_fs_vtable_t vtable = {0};
  assert(s_mounted && strcmp(path, H2_ESP_BOARD_FS_BASE_PATH) == 0);
  *fs = (h2_pal_fs_api_t){.vtable = &vtable};
  return H2_PAL_OK;
}

int main(void) {
  h2_pal_fs_api_t fs = {0};
  assert(h2_esp_board_fs_init(&fs) == H2_PAL_OK);
  assert(s_mounts == 1u && s_dl_prepares == 1u && s_data_prepares == 1u);

  /* Fail the last step after the real BSP has torn down the VFS, partition,
   * and Flash device. The retry must release only the bus that remains. */
  s_fail_bus_free = true;
  assert(h2_esp_board_fs_unmount("/data") == H2_PAL_FS_ERR_IO);
  assert(s_bus_active && !s_flash.attached && !s_partition_registered &&
         !s_mounted && s_bus_free_attempts == 1u);
  assert(h2_esp_board_fs_prepare("/dl") == H2_PAL_FS_ERR_IO);
  assert(s_bus_active && s_mounts == 1u && s_bus_free_attempts == 2u);
  s_fail_bus_free = false;
  assert(h2_esp_board_fs_unmount("/data") == H2_PAL_OK);
  assert(!s_bus_active && s_bus_free_attempts == 3u);

  /* A path unmount keeps the selected backend and prepare remounts it. */
  assert(h2_esp_board_fs_prepare("/dl") == H2_PAL_OK);
  assert(h2_esp_board_fs_prepare("/data") == H2_PAL_OK);
  assert(s_bus_initializations == 2u && s_mounts == 2u);
  assert(s_dl_prepares == 2u && s_data_prepares == 2u);
  assert(h2_esp_board_fs_deinit() == H2_PAL_OK);
  assert(!s_bus_active && s_bus_free_attempts == 4u);
  assert(h2_esp_board_fs_prepare("/data") == H2_PAL_ERR_INVALID_STATE);
  return 0;
}
