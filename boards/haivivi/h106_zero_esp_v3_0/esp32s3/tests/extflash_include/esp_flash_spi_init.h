#ifndef H2_TEST_EXTFLASH_ESP_FLASH_SPI_INIT_H
#define H2_TEST_EXTFLASH_ESP_FLASH_SPI_INIT_H

#include "driver/spi_master.h"
#include "esp_flash.h"
#include "hal/spi_flash_types.h"

typedef struct {
  spi_host_device_t host_id;
  int cs_io_num;
  esp_flash_io_mode_t io_mode;
  int cs_id;
  int freq_mhz;
} esp_flash_spi_device_config_t;

esp_err_t spi_bus_add_flash_device(esp_flash_t** out_chip,
                                   const esp_flash_spi_device_config_t* config);
esp_err_t spi_bus_remove_flash_device(esp_flash_t* chip);

#endif
