#ifndef H2_TEST_EXTFLASH_ESP_LOG_H
#define H2_TEST_EXTFLASH_ESP_LOG_H

#include <stdio.h>

/* Keep format checking without writing test logs or evaluating arguments. */
#define ESP_LOGE(tag, ...) \
  ((void)(tag), (void)sizeof(fprintf(stderr, __VA_ARGS__)))
#define ESP_LOGW(tag, ...) ESP_LOGE(tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) ESP_LOGE(tag, __VA_ARGS__)

#endif
