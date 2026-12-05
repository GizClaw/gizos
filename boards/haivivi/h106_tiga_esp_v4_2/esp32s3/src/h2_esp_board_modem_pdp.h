#ifndef H2_ESP_BOARD_MODEM_PDP_H
#define H2_ESP_BOARD_MODEM_PDP_H

#include "esp_err.h"
#include "esp_modem_c_api_types.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t h2_tiga_modem_configure_pdp(esp_modem_dce_t* modem, const char* apn,
                                      const char* protocol);

#ifdef __cplusplus
}
#endif

#endif
