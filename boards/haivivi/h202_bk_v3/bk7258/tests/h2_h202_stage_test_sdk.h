#ifndef H2_H202_STAGE_TEST_SDK_H
#define H2_H202_STAGE_TEST_SDK_H

#include <stdint.h>

#define BK_OK 0
#define BK_PARTITION_H2_STAGE 17
#define CONFIG_H2_STAGE_PARTITION_OFFSET 0x561000u
#define CONFIG_H2_STAGE_PARTITION_SIZE (2040u * 1024u)

typedef struct bk_logic_partition {
  uint32_t partition_start_addr;
  uint32_t partition_length;
} bk_logic_partition_t;

typedef enum { FLASH_PROTECT_NONE, FLASH_PROTECT_ALL } flash_protect_type_t;
const bk_logic_partition_t* bk_flash_partition_get_info(int id);
flash_protect_type_t bk_flash_get_protect_type(void);
int bk_flash_set_protect_type(flash_protect_type_t protect);
int bk_flash_read_bytes(uint32_t address, uint8_t* data, uint32_t len);
int bk_flash_write_bytes(uint32_t address, const uint8_t* data, uint32_t len);
int bk_flash_erase_sector(uint32_t address);

#endif
