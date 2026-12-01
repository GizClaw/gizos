#ifndef H2_TEST_EXTFLASH_ESP_FLASH_H
#define H2_TEST_EXTFLASH_ESP_FLASH_H

#include "esp_err.h"

#include <stdint.h>

typedef struct esp_flash_t esp_flash_t;

esp_err_t esp_flash_init(esp_flash_t* chip);
esp_err_t esp_flash_read_id(esp_flash_t* chip, uint32_t* out_id);
esp_err_t esp_flash_get_size(esp_flash_t* chip, uint32_t* out_size);

#endif
