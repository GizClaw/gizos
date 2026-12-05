#ifndef H2_BK_FLASH_FS_TEST_SDK_H
#define H2_BK_FLASH_FS_TEST_SDK_H

#include <stdint.h>

#define BK_OK 0
typedef enum { FLASH_PROTECT_NONE, FLASH_PROTECT_ALL } flash_protect_type_t;
flash_protect_type_t bk_flash_get_protect_type(void);
int bk_flash_set_protect_type(flash_protect_type_t protect);
int bk_flash_read_bytes(uint32_t address, uint8_t* data, uint32_t len);
int bk_flash_write_bytes(uint32_t address, const uint8_t* data, uint32_t len);
int bk_flash_erase_sector(uint32_t address);

#endif
