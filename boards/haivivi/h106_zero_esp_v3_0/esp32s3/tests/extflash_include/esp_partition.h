#ifndef H2_TEST_EXTFLASH_PARTITION_H
#define H2_TEST_EXTFLASH_PARTITION_H
#include "esp_err.h"
#include <stddef.h>

typedef enum { ESP_PARTITION_TYPE_DATA = 0x01 } esp_partition_type_t;
typedef enum {
  ESP_PARTITION_SUBTYPE_DATA_SPIFFS = 0x82,
  ESP_PARTITION_SUBTYPE_DATA_LITTLEFS = 0x83,
} esp_partition_subtype_t;
typedef struct {
  size_t size;
} esp_partition_t;
struct esp_flash_t;

esp_err_t esp_partition_register_external(
    struct esp_flash_t* flash, size_t offset, size_t size, const char* label,
    esp_partition_type_t type, esp_partition_subtype_t subtype,
    const esp_partition_t** out_partition);
esp_err_t esp_partition_deregister_external(const esp_partition_t* partition);
esp_err_t esp_partition_read(const esp_partition_t*, size_t, void*, size_t);
esp_err_t esp_partition_erase_range(const esp_partition_t*, size_t, size_t);
#endif
