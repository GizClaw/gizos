#include "h2_pal_unsupported.h"

static h2_pal_result_t get_info(void* user, h2_pal_bt_audio_sink_info_t* out) {
  (void)user;
  if (out == NULL) return H2_PAL_ERR_INVALID_ARG;
  *out = (h2_pal_bt_audio_sink_info_t){0};
  return H2_PAL_OK;
}

static h2_pal_result_t open_session(void* user,
                                    const h2_pal_bt_audio_sink_config_t* config,
                                    h2_pal_bt_audio_sink_session_t** out) {
  (void)user;
  (void)config;
  if (out != NULL) *out = NULL;
  return H2_PAL_ERR_UNSUPPORTED;
}

const h2_pal_bt_audio_sink_api_t* h2_pal_unsupported_bt_audio_sink_api(void) {
  static const h2_pal_bt_audio_sink_vtable_t vtable = {.get_info = get_info,
                                                       .open = open_session};
  static const h2_pal_bt_audio_sink_api_t api = {.vtable = &vtable};
  return &api;
}
