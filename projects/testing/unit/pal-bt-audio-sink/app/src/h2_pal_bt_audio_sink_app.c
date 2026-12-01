#include "h2_pal_bt_audio_sink_app.h"

#include <string.h>

enum { FRAME_MAX = 960, PHASE_SAMPLES = 8000, OP_TIMEOUT_MS = 1500 };

typedef struct playback {
  h2_audio_pcm_format_t format;
  int16_t samples[FRAME_MAX];
  uint16_t used;
  h2_pal_audio_track_t* track;
  bool speaker_started;
} playback_t;

static h2_pal_result_t close_track(playback_t* playback) {
  if (playback->track == NULL) return H2_PAL_OK;
  const h2_pal_result_t rc = h2_pal_audio_track_close(playback->track);
  if (rc == H2_PAL_OK) playback->track = NULL;
  return rc;
}

static h2_pal_result_t write_frames(const h2_pal_audio_api_t* api,
                                    playback_t* playback,
                                    const h2_audio_frame_t* pcm,
                                    h2_bt_sink_evidence_t* evidence) {
  if (!playback->speaker_started) {
    const h2_pal_result_t rc = h2_pal_audio_start_speaker(api);
    if (rc != H2_PAL_OK) return rc;
    playback->speaker_started = true;
  }
  if (playback->track == NULL) {
    const h2_audio_track_config_t config = {.name = "sink/playback",
                                            .format = playback->format,
                                            .volume_factor_milli = 1000u};
    const h2_pal_result_t rc =
        h2_pal_audio_create_track(api, &config, &playback->track);
    if (rc != H2_PAL_OK) return rc;
  }
  const int16_t* input = pcm->data;
  const uint32_t frame_samples = playback->format.frame_samples_per_channel;
  uint32_t remaining = pcm->samples_per_channel;
  while (remaining != 0u) {
    const uint32_t room = frame_samples - playback->used;
    const uint32_t count = remaining < room ? remaining : room;
    memcpy(playback->samples + playback->used, input, count * sizeof(input[0]));
    playback->used += count;
    input += count;
    remaining -= count;
    if (playback->used != frame_samples) continue;
    const size_t bytes = frame_samples * sizeof(input[0]);
    h2_audio_frame_t frame =
        h2_audio_frame_for_buffer(playback->samples, bytes, playback->format);
    frame.bytes = bytes;
    const h2_pal_result_t rc =
        h2_pal_audio_track_write(playback->track, &frame, OP_TIMEOUT_MS);
    if (rc != H2_PAL_OK) return rc;
    playback->used = 0u;
    ++evidence->speaker_frames;
  }
  return H2_PAL_OK;
}

static void measure(const h2_audio_frame_t* pcm,
                    h2_bt_sink_evidence_t* evidence) {
  const int16_t* samples = pcm->data;
  evidence->delivered_samples += pcm->samples_per_channel;
  for (uint32_t i = 0; i < pcm->samples_per_channel; ++i) {
    for (uint8_t c = 0; c < pcm->channels; ++c) {
      const int32_t value = samples[i * pcm->channels + c];
      const uint32_t magnitude = (uint32_t)(value < 0 ? -value : value);
      if (magnitude > evidence->channel_peak[c])
        evidence->channel_peak[c] = magnitude;
      evidence->channel_digest[c] =
          (evidence->channel_digest[c] ^ (uint16_t)value) * 16777619u;
    }
  }
}

static h2_pal_result_t receive(h2_runtime_t* runtime,
                               h2_pal_bt_audio_sink_session_t* session,
                               uint32_t timeout_ms, playback_t* playback,
                               h2_bt_sink_evidence_t* evidence) {
  const h2_pal_bt_audio_sink_vtable_t* api = runtime->bt_audio_sink->vtable;
  uint64_t begin = 0u, now = 0u;
  h2_pal_result_t rc = h2_pal_time_get_monotonic_ms(runtime->time, &begin);
  if (rc != H2_PAL_OK) return rc;
  uint32_t generation = 0u;
  do {
    int16_t storage[256];
    h2_audio_frame_t pcm = {.data = storage, .capacity = sizeof(storage)};
    uint32_t pcm_generation = 0u;
    const h2_pal_result_t read =
        api->read_pcm(session, &pcm, &pcm_generation, 100u);
    h2_pal_bt_audio_sink_status_t status = {0};
    rc = api->get_status(session, &status);
    if (rc != H2_PAL_OK) return rc;
    if (status.state == H2_PAL_BT_AUDIO_SINK_FAULT) return status.fault;
    if (status.generation != generation) {
      *evidence = (h2_bt_sink_evidence_t){0};
      playback->used = 0u;
      rc = close_track(playback);
      if (rc != H2_PAL_OK) return rc;
      generation = status.generation;
    }
    if (read == H2_PAL_OK && pcm_generation == generation &&
        status.state == H2_PAL_BT_AUDIO_SINK_STREAMING) {
      const bool render = playback->format.sample_rate_hz != 0u;
      const uint32_t rate =
          render ? playback->format.sample_rate_hz : status.source_rate_hz;
      const uint8_t channels =
          render ? playback->format.channels : status.source_channels;
      if (channels == 0u || channels > 2u ||
          (status.source_rate_hz != 44100u &&
           status.source_rate_hz != 48000u) ||
          pcm.sample_format != H2_AUDIO_SAMPLE_S16LE ||
          pcm.sample_rate_hz != rate || pcm.channels != channels ||
          pcm.samples_per_channel == 0u ||
          pcm.bytes !=
              (size_t)pcm.samples_per_channel * channels * sizeof(storage[0]) ||
          pcm.bytes > sizeof(storage))
        return H2_PAL_ERR_FORMAT;
      evidence->source_rate_hz = status.source_rate_hz;
      evidence->source_channels = status.source_channels;
      measure(&pcm, evidence);
      if (render) {
        rc = write_frames(runtime->audio, playback, &pcm, evidence);
        if (rc != H2_PAL_OK) return rc;
      }
      if (evidence->delivered_samples >= PHASE_SAMPLES &&
          (evidence->channel_peak[0] != 0u ||
           evidence->channel_peak[1] != 0u)) {
        return playback->track != NULL
                   ? h2_pal_audio_track_drain(playback->track, OP_TIMEOUT_MS)
                   : H2_PAL_OK;
      }
    } else if (read != H2_PAL_OK && read != H2_PAL_ERR_TIMEOUT &&
               read != H2_PAL_ERR_WOULD_BLOCK) {
      return read;
    }
    rc = h2_pal_time_get_monotonic_ms(runtime->time, &now);
    if (rc != H2_PAL_OK) return rc;
  } while (now - begin < timeout_ms);
  return H2_PAL_ERR_TIMEOUT;
}

static h2_pal_result_t run_phase(h2_runtime_t* runtime,
                                 const h2_bt_sink_app_config_t* config,
                                 h2_audio_pcm_format_t format) {
  const h2_pal_bt_audio_sink_vtable_t* api = runtime->bt_audio_sink->vtable;
  const h2_pal_bt_audio_sink_config_t options = {
      .name = config->device_name,
      .sample_rate_hz = format.sample_rate_hz,
      .channels = format.channels};
  const char* phase = format.sample_rate_hz != 0u ? "playback" : "negotiated";
  h2_pal_bt_audio_sink_session_t* session = NULL;
  playback_t playback = {.format = format};
  h2_bt_sink_evidence_t evidence = {0};
  h2_pal_result_t rc =
      h2_pal_bt_audio_sink_open(runtime->bt_audio_sink, &options, &session);
  if (rc == H2_PAL_OK) rc = api->start(session, OP_TIMEOUT_MS);
  if (rc == H2_PAL_OK) rc = api->set_admission(session, true);
  if (rc == H2_PAL_OK) {
    config->report(phase, NULL);
    rc = receive(runtime, session, config->phase_timeout_ms, &playback,
                 &evidence);
  }
  evidence.result = rc;
  while (session != NULL || playback.speaker_started) {
    h2_pal_result_t cleanup = H2_PAL_OK;
    if (session != NULL) {
      cleanup = api->stop(session, OP_TIMEOUT_MS);
      if (cleanup == H2_PAL_OK) cleanup = api->close(session);
      if (cleanup == H2_PAL_OK) session = NULL;
    }
    const h2_pal_result_t track = close_track(&playback);
    if (cleanup == H2_PAL_OK) cleanup = track;
    if (track == H2_PAL_OK && playback.speaker_started) {
      const h2_pal_result_t speaker = h2_pal_audio_stop_speaker(runtime->audio);
      if (speaker == H2_PAL_OK) playback.speaker_started = false;
      if (cleanup == H2_PAL_OK) cleanup = speaker;
    }
    if (cleanup != H2_PAL_OK) {
      const h2_bt_sink_evidence_t failure = {.result = cleanup};
      config->report("cleanup", &failure);
      (void)h2_pal_time_sleep_ms(runtime->time, 250u);
    }
  }
  config->report(phase, &evidence);
  return rc;
}

h2_pal_result_t h2_pal_bt_audio_sink_app_run(
    h2_runtime_t* runtime, const h2_bt_sink_app_config_t* config) {
  if (runtime == NULL || config == NULL || config->report == NULL ||
      config->phase_timeout_ms == 0u)
    return H2_PAL_ERR_INVALID_ARG;
  h2_pal_bt_audio_sink_info_t sink;
  h2_pal_result_t rc =
      h2_pal_bt_audio_sink_get_info(runtime->bt_audio_sink, &sink);
  if (rc != H2_PAL_OK) return rc;
  if (!sink.negotiated_pcm || !sink.pcm_16khz_mono)
    return H2_PAL_ERR_UNSUPPORTED;
  h2_audio_info_t audio = {0};
  rc = h2_pal_audio_get_info(runtime->audio, &audio);
  if (rc != H2_PAL_OK) return rc;
  const h2_audio_pcm_format_t format = audio.playback_format;
  if (format.sample_rate_hz != 16000u || format.channels != 1u ||
      format.sample_format != H2_AUDIO_SAMPLE_S16LE ||
      format.frame_samples_per_channel == 0u ||
      format.frame_samples_per_channel > FRAME_MAX)
    return H2_PAL_ERR_UNSUPPORTED;
  rc = run_phase(runtime, config, (h2_audio_pcm_format_t){0});
  return rc == H2_PAL_OK ? run_phase(runtime, config, format) : rc;
}
