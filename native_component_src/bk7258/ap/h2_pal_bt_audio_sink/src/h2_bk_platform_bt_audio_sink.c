#include "h2_bk_platform_bt_audio_sink.h"

#include <limits.h>
#include <stdatomic.h>
#include <string.h>

#include "h2_pcm_channels.h"
#ifdef H2_BK_BT_AUDIO_SINK_SDK_FAKE
#include "h2_bk_bt_audio_sink_test_sdk.h"
#else
#include "components/bluetooth/bk_dm_a2dp.h"
#include "components/bluetooth/bk_dm_bt.h"
#include "components/bluetooth/bk_dm_gap_bt.h"
#include "driver/sbc.h"
#include "h2_bk_platform_core.h"
#include "modules/audio_rsp.h"
#endif

enum {
  PACKET_MAX = 1024,
  PCM_MAX = 256,
  QUEUE_PACKETS = 8,
  QUEUE_PCM = 24,
  BD_ADDR_BYTES = 6,
  LINK_STATE_BITS = 3,
  LINK_STATE_MASK = (1u << LINK_STATE_BITS) - 1u,
};

typedef enum profile_phase {
  PROFILE_NONE,
  PROFILE_STARTING,
  PROFILE_STARTED,
  PROFILE_STOPPING,
  PROFILE_START_FAILED,
  PROFILE_STOP_FAILED,
} profile_phase_t;

typedef struct media_packet {
  uint32_t generation;
  uint16_t len;
  uint8_t bytes[PACKET_MAX + 3];
} media_packet_t;

typedef struct pcm_packet {
  uint32_t generation;
  uint32_t rate;
  uint16_t samples;
  uint8_t channels;
  int16_t pcm[PCM_MAX];
} pcm_packet_t;

struct h2_pal_bt_audio_sink_session {
  char name[64];
  bool convert;
  h2_pal_queue_t* media;
  h2_pal_queue_t* pcm;
  h2_pal_task_t* worker;
  bool data_registered;
  /* Owned by the serial BK A2DP event callback while the profile is active. */
  uint8_t peer[BD_ADDR_BYTES];
  bool media_started;
  atomic_bool occupied;
  atomic_bool admitted;
  atomic_bool stopping;
  atomic_bool reading;
  atomic_bool worker_exited;
  atomic_uint callbacks;
  atomic_uint generation;
  atomic_uint profile;
  /* Publish link state and codec together for concurrent readers. */
  atomic_uint link;
  atomic_int fault;
};

static h2_pal_bt_audio_sink_session_t sink;

static h2_pal_result_t sdk_result(int result) {
  return result == 0 ? H2_PAL_OK : H2_PAL_ERR_IO;
}

static bool owned(h2_pal_bt_audio_sink_session_t* session) {
  return session == &sink && atomic_load(&sink.occupied);
}

static uint64_t now_ms(void) {
  uint64_t time = 0;
  (void)h2_pal_time_get_monotonic_ms(h2_bk_platform_time_api(), &time);
  return time;
}

static void advance_generation(void) {
  (void)atomic_fetch_add(&sink.generation, 1u);
}

static void fault(h2_pal_result_t error) {
  atomic_store(&sink.fault, error);
  advance_generation();
}

static h2_pal_bt_audio_sink_state_t link_state(unsigned link) {
  return (h2_pal_bt_audio_sink_state_t)(link & LINK_STATE_MASK);
}

static void publish_link(h2_pal_bt_audio_sink_state_t state, unsigned codec) {
  atomic_store(&sink.link, (codec << LINK_STATE_BITS) | (unsigned)state);
}

static void on_gap(bk_gap_bt_cb_event_t event, bk_bt_gap_cb_param_t* param) {
  if (param != NULL && event == BK_BT_GAP_CFM_REQ_EVT &&
      atomic_load(&sink.profile) == PROFILE_STARTED &&
      !atomic_load(&sink.stopping)) {
    (void)bk_bt_gap_ssp_confirm_reply(
        param->cfm_req.bda,
        atomic_load(&sink.admitted) &&
            link_state(atomic_load(&sink.link)) == H2_PAL_BT_AUDIO_SINK_READY);
  }
}

static bool active_peer(const uint8_t address[BD_ADDR_BYTES]) {
  const unsigned state = link_state(atomic_load(&sink.link));
  return (state == H2_PAL_BT_AUDIO_SINK_CONNECTED ||
          state == H2_PAL_BT_AUDIO_SINK_STREAMING) &&
         memcmp(sink.peer, address, sizeof(sink.peer)) == 0;
}

static void update_media_state(unsigned codec) {
  publish_link(sink.media_started && codec != 0u
                   ? H2_PAL_BT_AUDIO_SINK_STREAMING
                   : H2_PAL_BT_AUDIO_SINK_CONNECTED,
               codec);
}

static void on_a2dp(bk_a2dp_cb_event_t event, bk_a2dp_cb_param_t* param) {
  if (param == NULL) return;
  (void)atomic_fetch_add(&sink.callbacks, 1u);
  if (event == BK_A2DP_PROF_STATE_EVT && param->a2dp_prof_stat.role == 1) {
    if (param->a2dp_prof_stat.action == 0 &&
        atomic_load(&sink.profile) == PROFILE_STARTING) {
      atomic_store(&sink.profile, param->a2dp_prof_stat.status == 0
                                      ? PROFILE_STARTED
                                      : PROFILE_START_FAILED);
    } else if (param->a2dp_prof_stat.action == 1 &&
               atomic_load(&sink.profile) == PROFILE_STOPPING) {
      atomic_store(&sink.profile, param->a2dp_prof_stat.status == 0
                                      ? PROFILE_NONE
                                      : PROFILE_STOP_FAILED);
    }
    goto done;
  }
  if (atomic_load(&sink.stopping) ||
      atomic_load(&sink.profile) != PROFILE_STARTED)
    goto done;
  switch (event) {
    case BK_A2DP_CONNECTION_STATE_EVT: {
      const bool selected = active_peer(param->conn_state.remote_bda);
      if (param->conn_state.state == BK_A2DP_CONNECTION_STATE_DISCONNECTED) {
        if (!selected) break;
        sink.media_started = false;
        advance_generation();
        publish_link(H2_PAL_BT_AUDIO_SINK_READY, 0u);
      } else if (param->conn_state.state ==
                 BK_A2DP_CONNECTION_STATE_CONNECTED) {
        if (selected) break;
        if (atomic_load(&sink.admitted) &&
            link_state(atomic_load(&sink.link)) == H2_PAL_BT_AUDIO_SINK_READY) {
          memcpy(sink.peer, param->conn_state.remote_bda, sizeof(sink.peer));
          advance_generation();
          publish_link(H2_PAL_BT_AUDIO_SINK_CONNECTED, 0u);
        } else {
          (void)bk_bt_a2dp_sink_disconnect(param->conn_state.remote_bda);
        }
      }
      break;
    }
    case BK_A2DP_AUDIO_CFG_EVT: {
      if (!active_peer(param->audio_cfg.remote_bda)) break;
      const bk_a2dp_mcc_t* codec = &param->audio_cfg.mcc;
      uint32_t rate = codec->cie.sbc_codec.sample_rate;
      unsigned channels = codec->cie.sbc_codec.channels;
      if (codec->type != BK_A2DP_CODEC_TYPE_SBC ||
          (rate != 44100u && rate != 48000u) ||
          (channels != 1u && channels != 2u)) {
        fault(H2_PAL_ERR_UNSUPPORTED);
        break;
      }
      advance_generation();
      update_media_state((rate << 2u) | channels);
      break;
    }
    case BK_A2DP_AUDIO_STATE_EVT:
      if (!active_peer(param->audio_state.remote_bda)) break;
      sink.media_started =
          param->audio_state.state == BK_A2DP_AUDIO_STATE_STARTED;
      if (!sink.media_started) advance_generation();
      update_media_state(atomic_load(&sink.link) >> LINK_STATE_BITS);
      break;
    default:
      break;
  }
done:
  (void)atomic_fetch_sub(&sink.callbacks, 1u);
}

static void on_media(const uint8_t* bytes, uint16_t len) {
  (void)atomic_fetch_add(&sink.callbacks, 1u);
  if (!atomic_load(&sink.stopping) &&
      atomic_load(&sink.profile) == PROFILE_STARTED &&
      link_state(atomic_load(&sink.link)) == H2_PAL_BT_AUDIO_SINK_STREAMING &&
      atomic_load(&sink.fault) == H2_PAL_OK) {
    if (bytes != NULL && len > 1u && len <= PACKET_MAX) {
      media_packet_t packet = {.generation = atomic_load(&sink.generation),
                               .len = len};
      memcpy(packet.bytes, bytes, len);
      if (h2_pal_queue_send(h2_bk_platform_queue_api(), sink.media, &packet,
                            0u) != H2_PAL_OK)
        advance_generation();
    } else {
      advance_generation();
    }
  }
  (void)atomic_fetch_sub(&sink.callbacks, 1u);
}

static h2_pal_result_t queue_pcm(sbcdecodercontext_t* decoder,
                                 uint32_t generation, bool convert) {
  if (decoder->pcm_length == 0 || decoder->pcm_length > 128 ||
      (decoder->channel_number != 1 && decoder->channel_number != 2))
    return H2_PAL_ERR_FORMAT;
  pcm_packet_t output = {.generation = generation};
  output.rate = (uint32_t)decoder->sample_rate;
  output.channels = (uint8_t)decoder->channel_number;
  output.samples = (uint16_t)decoder->pcm_length;
  if (convert) {
    int16_t mono[128];
    h2_audio_frame_t source = {.data = decoder->pcm_sample,
                               .capacity = sizeof(decoder->pcm_sample),
                               .bytes = output.samples * output.channels * 2u,
                               .sample_rate_hz = output.rate,
                               .channels = output.channels,
                               .sample_format = H2_AUDIO_SAMPLE_S16LE};
    h2_audio_frame_t destination = {.data = mono,
                                    .capacity = sizeof(mono),
                                    .sample_rate_hz = output.rate,
                                    .channels = 1u,
                                    .sample_format = H2_AUDIO_SAMPLE_S16LE};
    const uint8_t lanes[] = {0, 1};
    h2_pal_result_t rc =
        h2_pcm_s16_select_mono(&source, &destination, lanes, output.channels);
    if (rc != H2_PAL_OK) return rc;
    uint32_t input = destination.samples_per_channel;
    uint32_t produced = PCM_MAX;
    rc = sdk_result(bk_aud_rsp_process(mono, &input, output.pcm, &produced));
    if (rc != H2_PAL_OK || input != destination.samples_per_channel ||
        produced > PCM_MAX)
      return H2_PAL_ERR_IO;
    output.rate = 16000u;
    output.channels = 1u;
    output.samples = (uint16_t)produced;
  } else {
    memcpy(output.pcm, decoder->pcm_sample,
           output.samples * output.channels * sizeof(int16_t));
  }
  if (output.samples == 0u || generation != atomic_load(&sink.generation))
    return H2_PAL_OK;
  return h2_pal_queue_send(h2_bk_platform_queue_api(), sink.pcm, &output, 0u);
}

static void decode_worker(void* user) {
  (void)user;
  const h2_pal_queue_api_t* queue = h2_bk_platform_queue_api();
  bool decoder_ready = false, resample_ready = false;
  uint32_t generation = 0u;
  sbcdecodercontext_t decoder = {0};
  media_packet_t input;
  while (h2_pal_queue_recv(queue, sink.media, &input,
                           H2_PAL_QUEUE_WAIT_FOREVER) == H2_PAL_OK) {
    if (atomic_load(&sink.stopping) ||
        input.generation != atomic_load(&sink.generation))
      continue;
    if (generation != input.generation) {
      if (resample_ready) {
        (void)bk_aud_rsp_deinit();
        resample_ready = false;
      }
      if (decoder_ready) {
        (void)bk_sbc_decoder_deinit();
        decoder = (sbcdecodercontext_t){0};
        decoder_ready = false;
      }
    }
    if (!decoder_ready) {
      if (bk_sbc_decoder_init(&decoder) != 0) {
        fault(H2_PAL_ERR_IO);
        break;
      }
      decoder_ready = true;
    }
    generation = input.generation;
    const unsigned frames = input.bytes[0] & 15u;
    if (frames == 0u || (input.bytes[0] & 0xf0u) ||
        (input.len - 1u) % frames != 0u)
      continue;
    const uint32_t encoded = (input.len - 1u) / frames;
    if (encoded < 4u) continue;
    for (unsigned i = 0; i < frames && !atomic_load(&sink.stopping); ++i) {
      const uint8_t* sbc = input.bytes + 1u + i * encoded;
      if (sbc[0] != 0x9cu ||
          bk_sbc_decoder_frame_decode(&decoder, sbc, encoded) < 0) {
        advance_generation();
        break;
      }
      if (sink.convert && !resample_ready) {
        aud_rsp_cfg_t config = {.src_rate = decoder.sample_rate,
                                .src_ch = 1,
                                .src_bits = 16,
                                .dest_rate = 16000,
                                .dest_ch = 1,
                                .dest_bits = 16,
                                .complexity = 6};
        if (bk_aud_rsp_init(config) != 0) {
          fault(H2_PAL_ERR_IO);
          break;
        }
        resample_ready = true;
      }
      if (queue_pcm(&decoder, generation, sink.convert) != H2_PAL_OK) {
        advance_generation();
        break;
      }
    }
  }
  if (resample_ready) (void)bk_aud_rsp_deinit();
  if (decoder_ready) (void)bk_sbc_decoder_deinit();
  atomic_store(&sink.worker_exited, true);
}

static h2_pal_result_t get_info(void* user, h2_pal_bt_audio_sink_info_t* out) {
  (void)user;
  *out = (h2_pal_bt_audio_sink_info_t){.negotiated_pcm = true,
                                       .pcm_16khz_mono = true};
  return H2_PAL_OK;
}

static h2_pal_result_t open_sink(void* user,
                                 const h2_pal_bt_audio_sink_config_t* config,
                                 h2_pal_bt_audio_sink_session_t** out) {
  (void)user;
  if (config->name == NULL || config->name[0] == '\0')
    return H2_PAL_ERR_INVALID_ARG;
  const size_t len = strlen(config->name);
  if (len >= sizeof(sink.name)) return H2_PAL_ERR_INVALID_ARG;
  const bool convert =
      config->sample_rate_hz == 16000u && config->channels == 1u;
  if (!convert && (config->sample_rate_hz != 0u || config->channels != 0u))
    return H2_PAL_ERR_UNSUPPORTED;
  if (atomic_exchange(&sink.occupied, true)) return H2_PAL_ERR_BUSY;
  memcpy(sink.name, config->name, len + 1u);
  sink.convert = convert;
  sink.media_started = false;
  atomic_store(&sink.stopping, false);
  atomic_store(&sink.admitted, false);
  publish_link(H2_PAL_BT_AUDIO_SINK_IDLE, 0u);
  atomic_store(&sink.fault, H2_PAL_OK);
  advance_generation();
  const h2_pal_queue_api_t* queue = h2_bk_platform_queue_api();
  const h2_pal_queue_config_t media_config = {
      .name = "a2dp/media",
      .item_size = sizeof(media_packet_t),
      .item_count = QUEUE_PACKETS};
  const h2_pal_queue_config_t pcm_config = {.name = "a2dp/pcm",
                                            .item_size = sizeof(pcm_packet_t),
                                            .item_count = QUEUE_PCM};
  h2_pal_result_t rc = h2_pal_queue_create(queue, &media_config, &sink.media);
  if (rc == H2_PAL_OK) rc = h2_pal_queue_create(queue, &pcm_config, &sink.pcm);
  if (rc != H2_PAL_OK) {
    if (sink.media != NULL) h2_pal_queue_destroy(queue, sink.media);
    sink.media = NULL;
    atomic_store(&sink.occupied, false);
    return rc;
  }
  *out = &sink;
  return H2_PAL_OK;
}

static bool wait_for_progress(uint64_t begin, uint32_t timeout_ms) {
  const uint64_t elapsed = now_ms() - begin;
  if (elapsed >= timeout_ms) return false;
  const uint32_t remaining = timeout_ms - (uint32_t)elapsed;
  (void)h2_pal_time_sleep_ms(h2_bk_platform_time_api(),
                             remaining < 5u ? remaining : 5u);
  return true;
}

static h2_pal_result_t wait_profile(unsigned pending, uint64_t begin,
                                    uint32_t timeout_ms) {
  while (atomic_load(&sink.profile) == pending) {
    if (!wait_for_progress(begin, timeout_ms)) return H2_PAL_ERR_TIMEOUT;
  }
  return H2_PAL_OK;
}

static h2_pal_result_t start_sink(h2_pal_bt_audio_sink_session_t* session,
                                  uint32_t timeout_ms) {
  if (!owned(session)) return H2_PAL_ERR_INVALID_ARG;
  if (atomic_load(&sink.stopping) || sink.worker != NULL ||
      atomic_load(&sink.profile) != PROFILE_NONE)
    return H2_PAL_ERR_INVALID_STATE;
  const uint64_t begin = now_ms();
  h2_pal_result_t rc = sdk_result(bk_bt_gap_register_callback(on_gap));
  if (rc == H2_PAL_OK) rc = sdk_result(bk_bt_a2dp_register_callback(on_a2dp));
  if (rc == H2_PAL_OK)
    rc = sdk_result(bk_bt_gap_set_local_name((uint8_t*)sink.name,
                                             (uint8_t)strlen(sink.name)));
  if (rc == H2_PAL_OK)
    rc = sdk_result(bk_bt_gap_set_visibility(BK_BT_NON_CONNECTABLE,
                                             BK_BT_NON_DISCOVERABLE));
  if (rc != H2_PAL_OK) return rc;
  atomic_store(&sink.profile, PROFILE_STARTING);
  rc = sdk_result(bk_bt_a2dp_sink_init(0));
  if (rc != H2_PAL_OK) {
    atomic_store(&sink.profile, PROFILE_NONE);
    return rc;
  }
  rc = wait_profile(PROFILE_STARTING, begin, timeout_ms);
  if (rc != H2_PAL_OK) return rc;
  if (atomic_load(&sink.profile) != PROFILE_STARTED) return H2_PAL_ERR_IO;
  rc = sdk_result(bk_bt_a2dp_sink_register_data_callback(on_media));
  if (rc != H2_PAL_OK) return rc;
  sink.data_registered = true;
  const h2_pal_task_options_t options = {.name = "bk/a2dp",
                                         .min_stack_size = 8192u};
  atomic_store(&sink.worker_exited, false);
  rc = h2_pal_task_start(h2_bk_platform_task_api(), &options, decode_worker,
                         NULL, &sink.worker);
  if (rc == H2_PAL_OK) publish_link(H2_PAL_BT_AUDIO_SINK_READY, 0u);
  return rc;
}

static h2_pal_result_t admission(h2_pal_bt_audio_sink_session_t* session,
                                 bool enabled) {
  if (!owned(session) || atomic_load(&sink.stopping) || sink.worker == NULL)
    return H2_PAL_ERR_INVALID_STATE;
  if (!enabled) atomic_store(&sink.admitted, false);
  const int rc = bk_bt_gap_set_visibility(
      enabled ? BK_BT_CONNECTABLE : BK_BT_NON_CONNECTABLE,
      enabled ? BK_BT_DISCOVERABLE : BK_BT_NON_DISCOVERABLE);
  if (rc == 0 && enabled) atomic_store(&sink.admitted, true);
  return sdk_result(rc);
}

static h2_pal_result_t status(h2_pal_bt_audio_sink_session_t* session,
                              h2_pal_bt_audio_sink_status_t* out) {
  if (!owned(session) || out == NULL) return H2_PAL_ERR_INVALID_ARG;
  const unsigned link = atomic_load(&sink.link);
  const unsigned codec = link >> LINK_STATE_BITS;
  const h2_pal_result_t error = atomic_load(&sink.fault);
  *out = (h2_pal_bt_audio_sink_status_t){
      .state =
          error != H2_PAL_OK ? H2_PAL_BT_AUDIO_SINK_FAULT : link_state(link),
      .generation = atomic_load(&sink.generation),
      .source_rate_hz = codec >> 2u,
      .source_channels = codec & 3u,
      .fault = error};
  return H2_PAL_OK;
}

static h2_pal_result_t read_pcm(h2_pal_bt_audio_sink_session_t* session,
                                h2_audio_frame_t* frame, uint32_t* generation,
                                uint32_t timeout_ms) {
  if (!owned(session) || frame == NULL || frame->data == NULL ||
      generation == NULL)
    return H2_PAL_ERR_INVALID_ARG;
  frame->bytes = 0u;
  *generation = atomic_load(&sink.generation);
  if (atomic_exchange(&sink.reading, true)) return H2_PAL_ERR_BUSY;
  h2_pal_result_t rc = H2_PAL_ERR_CLOSED;
  if (!atomic_load(&sink.stopping)) {
    const size_t capacity = frame->capacity;
    pcm_packet_t data;
    rc = h2_pal_queue_recv(h2_bk_platform_queue_api(), sink.pcm, &data,
                           timeout_ms);
    if (atomic_load(&sink.stopping))
      rc = H2_PAL_ERR_CLOSED;
    else if (rc == H2_PAL_ERR_TIMEOUT && timeout_ms == 0u)
      rc = H2_PAL_ERR_WOULD_BLOCK;
    else if (rc == H2_PAL_OK) {
      const size_t bytes = data.samples * data.channels * sizeof(int16_t);
      if (data.generation != atomic_load(&sink.generation))
        rc = H2_PAL_ERR_WOULD_BLOCK;
      else if (capacity < bytes)
        rc = H2_PAL_ERR_NO_SPACE;
      else {
        memcpy(frame->data, data.pcm, bytes);
        frame->bytes = bytes;
        frame->sample_rate_hz = data.rate;
        frame->channels = data.channels;
        frame->samples_per_channel = data.samples;
        frame->sample_format = H2_AUDIO_SAMPLE_S16LE;
        *generation = data.generation;
      }
    }
  }
  atomic_store(&sink.reading, false);
  return rc;
}

static h2_pal_result_t stop_sink(h2_pal_bt_audio_sink_session_t* session,
                                 uint32_t timeout_ms) {
  if (!owned(session)) return H2_PAL_ERR_INVALID_ARG;
  const uint64_t begin = now_ms();
  atomic_store(&sink.stopping, true);
  atomic_store(&sink.admitted, false);
  const h2_pal_queue_api_t* queue = h2_bk_platform_queue_api();
  (void)h2_pal_queue_close(queue, sink.pcm);
  (void)h2_pal_queue_close(queue, sink.media);
  if (sink.data_registered) {
    /* The pinned BK host dispatch reads the registered callback at delivery.
     * Clear the data route before requesting profile teardown. */
    const h2_pal_result_t rc =
        sdk_result(bk_bt_a2dp_sink_register_data_callback(NULL));
    if (rc != H2_PAL_OK) return rc;
    sink.data_registered = false;
  }
  if (atomic_load(&sink.profile) != PROFILE_NONE) {
    const h2_pal_result_t hidden = sdk_result(bk_bt_gap_set_visibility(
        BK_BT_NON_CONNECTABLE, BK_BT_NON_DISCOVERABLE));
    if (hidden != H2_PAL_OK) return hidden;
    const h2_pal_result_t started =
        wait_profile(PROFILE_STARTING, begin, timeout_ms);
    if (started != H2_PAL_OK) return started;
    if (atomic_load(&sink.profile) == PROFILE_STARTED) {
      atomic_store(&sink.profile, PROFILE_STOPPING);
      if (bk_bt_a2dp_sink_deinit() != 0) {
        atomic_store(&sink.profile, PROFILE_STARTED);
        return H2_PAL_ERR_IO;
      }
    } else if (atomic_load(&sink.profile) == PROFILE_START_FAILED) {
      atomic_store(&sink.profile, PROFILE_NONE);
    }
    const h2_pal_result_t stopped =
        wait_profile(PROFILE_STOPPING, begin, timeout_ms);
    if (stopped != H2_PAL_OK) return stopped;
    if (atomic_load(&sink.profile) != PROFILE_NONE) return H2_PAL_ERR_IO;
  }
  while ((sink.worker != NULL && !atomic_load(&sink.worker_exited)) ||
         atomic_load(&sink.callbacks) != 0u || atomic_load(&sink.reading)) {
    if (!wait_for_progress(begin, timeout_ms)) return H2_PAL_ERR_TIMEOUT;
  }
  if (sink.worker != NULL) {
    const h2_pal_result_t rc =
        h2_pal_task_join(h2_bk_platform_task_api(), sink.worker);
    if (rc != H2_PAL_OK) return rc;
    sink.worker = NULL;
  }
  publish_link(H2_PAL_BT_AUDIO_SINK_IDLE, 0u);
  atomic_store(&sink.fault, H2_PAL_OK);
  return H2_PAL_OK;
}

static h2_pal_result_t close_sink(h2_pal_bt_audio_sink_session_t* session) {
  if (!owned(session)) return H2_PAL_ERR_INVALID_ARG;
  if (sink.worker != NULL || sink.data_registered ||
      atomic_load(&sink.profile) != PROFILE_NONE ||
      atomic_load(&sink.callbacks) != 0u || atomic_load(&sink.reading))
    return H2_PAL_ERR_BUSY;
  atomic_store(&sink.stopping, true);
  const h2_pal_queue_api_t* queue = h2_bk_platform_queue_api();
  h2_pal_queue_destroy(queue, sink.pcm);
  h2_pal_queue_destroy(queue, sink.media);
  sink.pcm = NULL;
  sink.media = NULL;
  atomic_store(&sink.occupied, false);
  return H2_PAL_OK;
}

const h2_pal_bt_audio_sink_api_t* h2_bk_platform_bt_audio_sink(void) {
  static const h2_pal_bt_audio_sink_vtable_t vtable = {
      .get_info = get_info,
      .open = open_sink,
      .start = start_sink,
      .set_admission = admission,
      .get_status = status,
      .read_pcm = read_pcm,
      .stop = stop_sink,
      .close = close_sink};
  static const h2_pal_bt_audio_sink_api_t api = {.vtable = &vtable};
  return &api;
}
