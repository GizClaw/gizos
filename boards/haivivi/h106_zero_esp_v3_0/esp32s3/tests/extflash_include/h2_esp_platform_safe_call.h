#ifndef H2_TEST_EXTFLASH_PLATFORM_SAFE_CALL_H
#define H2_TEST_EXTFLASH_PLATFORM_SAFE_CALL_H

#include "core/h2_pal_errors.h"

#include <stddef.h>
#include <stdint.h>

typedef void (*h2_esp_platform_safe_call_cb_t)(void* context);

h2_pal_result_t h2_esp_platform_safe_call(
    h2_esp_platform_safe_call_cb_t callback, void* context, size_t context_size,
    size_t stack_depth);
h2_pal_result_t h2_esp_platform_safe_io_acquire(uint8_t** out_buffer,
                                                size_t* out_capacity);
void h2_esp_platform_safe_io_release(void);

#endif
