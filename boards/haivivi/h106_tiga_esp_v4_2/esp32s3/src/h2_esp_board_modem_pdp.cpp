#include "h2_esp_board_modem_pdp.h"

#include "cxx_include/esp_modem_api.hpp"
#include "esp_private/c_api_wrapper.hpp"

#include <memory>

esp_err_t h2_tiga_modem_configure_pdp(esp_modem_dce_t* modem, const char* apn,
                                      const char* protocol) {
  if (modem == nullptr || modem->dce == nullptr || apn == nullptr ||
      apn[0] == '\0' || protocol == nullptr) {
    return ESP_ERR_INVALID_ARG;
  }
  auto context = std::make_unique<esp_modem::PdpContext>(apn);
  context->context_id = 1u;
  context->protocol_type = protocol;
  // Keep the PDP family when esp_modem applies the context during PPP startup.
  static_cast<esp_modem::DCE*>(modem->dce)
      ->get_module()
      ->configure_pdp_context(std::move(context));
  return ESP_OK;
}
