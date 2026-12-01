#ifndef H2_PAL_BT_AUDIO_SINK_H
#define H2_PAL_BT_AUDIO_SINK_H

#include "hal/h2_pal_audio.h"

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct h2_pal_bt_audio_sink_session h2_pal_bt_audio_sink_session_t;

typedef enum h2_pal_bt_audio_sink_state {
  H2_PAL_BT_AUDIO_SINK_IDLE = 0,
  H2_PAL_BT_AUDIO_SINK_READY,
  H2_PAL_BT_AUDIO_SINK_CONNECTED,
  H2_PAL_BT_AUDIO_SINK_STREAMING,
  H2_PAL_BT_AUDIO_SINK_FAULT,
} h2_pal_bt_audio_sink_state_t;

typedef struct h2_pal_bt_audio_sink_info {
  bool negotiated_pcm;
  /** A provider may offer the 16 kHz mono format independently of source. */
  bool pcm_16khz_mono;
} h2_pal_bt_audio_sink_info_t;

typedef struct h2_pal_bt_audio_sink_config {
  /** Nonempty display name. Provider copies it before open returns. */
  const char* name;
  /** Zero rate and channels select the negotiated format. */
  uint32_t sample_rate_hz;
  uint8_t channels;
} h2_pal_bt_audio_sink_config_t;

typedef struct h2_pal_bt_audio_sink_status {
  h2_pal_bt_audio_sink_state_t state;
  uint32_t generation;
  uint32_t source_rate_hz;
  uint8_t source_channels;
  h2_pal_result_t fault;
} h2_pal_bt_audio_sink_status_t;

/** Caller serializes control operations in task context. One read may run
 * concurrently with stop. A stopped session wakes reads with CLOSED, and
 * may close only after readers have returned. Stop/close failure retains
 * ownership so the caller can retry. Runtime only borrows the provider.
 * Start keeps admission closed. Read uses caller-owned storage with timeout
 * in milliseconds (zero polls), and publishes the generation of the PCM.
 * Output is S16LE. A generation change invalidates partially assembled PCM.
 */
typedef struct h2_pal_bt_audio_sink_vtable {
  h2_pal_result_t (*get_info)(void* user, h2_pal_bt_audio_sink_info_t* out);
  h2_pal_result_t (*open)(void* user,
                          const h2_pal_bt_audio_sink_config_t* config,
                          h2_pal_bt_audio_sink_session_t** out);
  h2_pal_result_t (*start)(h2_pal_bt_audio_sink_session_t* session,
                           uint32_t timeout_ms);
  h2_pal_result_t (*set_admission)(h2_pal_bt_audio_sink_session_t* session,
                                   bool enabled);
  h2_pal_result_t (*get_status)(h2_pal_bt_audio_sink_session_t* session,
                                h2_pal_bt_audio_sink_status_t* out);
  h2_pal_result_t (*read_pcm)(h2_pal_bt_audio_sink_session_t* session,
                              h2_audio_frame_t* frame, uint32_t* generation,
                              uint32_t timeout_ms);
  h2_pal_result_t (*stop)(h2_pal_bt_audio_sink_session_t* session,
                          uint32_t timeout_ms);
  h2_pal_result_t (*close)(h2_pal_bt_audio_sink_session_t* session);
} h2_pal_bt_audio_sink_vtable_t;

typedef struct h2_pal_bt_audio_sink_api {
  void* user;
  const h2_pal_bt_audio_sink_vtable_t* vtable;
} h2_pal_bt_audio_sink_api_t;

static inline h2_pal_result_t h2_pal_bt_audio_sink_get_info(
    const h2_pal_bt_audio_sink_api_t* api, h2_pal_bt_audio_sink_info_t* out) {
  if (api == NULL || out == NULL) return H2_PAL_ERR_INVALID_ARG;
  out->negotiated_pcm = false;
  out->pcm_16khz_mono = false;
  return api->vtable != NULL && api->vtable->get_info != NULL
             ? api->vtable->get_info(api->user, out)
             : H2_PAL_ERR_UNSUPPORTED;
}

static inline h2_pal_result_t h2_pal_bt_audio_sink_open(
    const h2_pal_bt_audio_sink_api_t* api,
    const h2_pal_bt_audio_sink_config_t* config,
    h2_pal_bt_audio_sink_session_t** out) {
  if (out != NULL) *out = NULL;
  if (api == NULL || config == NULL || out == NULL)
    return H2_PAL_ERR_INVALID_ARG;
  return api->vtable != NULL && api->vtable->open != NULL
             ? api->vtable->open(api->user, config, out)
             : H2_PAL_ERR_UNSUPPORTED;
}

#ifdef __cplusplus
}
#endif

#endif
