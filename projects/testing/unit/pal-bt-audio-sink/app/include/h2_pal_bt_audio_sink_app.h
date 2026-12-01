#ifndef H2_PAL_BT_AUDIO_SINK_APP_H
#define H2_PAL_BT_AUDIO_SINK_APP_H

#include "h2_runtime.h"

typedef struct h2_bt_sink_evidence {
  h2_pal_result_t result;
  uint32_t source_rate_hz;
  uint8_t source_channels;
  uint32_t delivered_samples;
  uint32_t speaker_frames;
  uint32_t channel_peak[2];
  uint32_t channel_digest[2];
} h2_bt_sink_evidence_t;

typedef struct h2_bt_sink_app_config {
  const char* device_name;
  uint32_t phase_timeout_ms;
  void (*report)(const char* phase, const h2_bt_sink_evidence_t* evidence);
} h2_bt_sink_app_config_t;

/** Runs negotiated PCM capture, then reopens the Sink for board playback.
 * The entry owns Runtime. The App retains handles and retries failed cleanup
 * before allowing the entry to destroy their borrowed dependencies. */
h2_pal_result_t h2_pal_bt_audio_sink_app_run(
    h2_runtime_t* runtime, const h2_bt_sink_app_config_t* config);

#endif
