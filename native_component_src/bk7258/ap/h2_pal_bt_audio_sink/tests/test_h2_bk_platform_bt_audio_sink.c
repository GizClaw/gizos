#include "h2_bk_bt_audio_sink_test_sdk.h"

#include <assert.h>
#include <stdatomic.h>
#include <string.h>

#include "h2_bk_platform_bt_audio_sink.h"
#include "h2_desktop_platform.h"

static bk_a2dp_cb_t events;
static bk_bt_sink_data_cb_t media;
static bk_bt_gap_cb_t gap;
static bool visible;
static bool defer_start;
static bool defer_stop;
static bool fail_data_registration;
static unsigned rejected;
static int pairing;
static unsigned converter_rate;
static unsigned converter_phase;
static atomic_bool force_queue_full;
static atomic_bool read_waiting;
static atomic_bool hold_send;
static atomic_bool send_waiting;
static h2_pal_queue_vtable_t queue_vtable;
static h2_pal_queue_api_t queue_api;

const h2_pal_queue_api_t* h2_bk_platform_queue_api(void) { return &queue_api; }
const h2_pal_task_api_t* h2_bk_platform_task_api(void) {
  return h2_desktop_platform_task_api();
}
const h2_pal_time_api_t* h2_bk_platform_time_api(void) {
  return h2_desktop_platform_time_api();
}

static int fake_send(void* user, h2_pal_queue_t* queue, const void* item,
                     uint32_t timeout) {
  if (atomic_exchange(&force_queue_full, false)) return H2_PAL_ERR_FULL;
  if (atomic_load(&hold_send)) {
    atomic_store(&send_waiting, true);
    while (atomic_load(&hold_send))
      assert(h2_pal_time_sleep_ms(h2_bk_platform_time_api(), 1u) == H2_PAL_OK);
  }
  return h2_desktop_platform_queue_api()->vtable->send(user, queue, item,
                                                       timeout);
}

static int watch_recv(void* user, h2_pal_queue_t* queue, void* item,
                      uint32_t timeout) {
  if (timeout == 2000u) atomic_store(&read_waiting, true);
  return h2_desktop_platform_queue_api()->vtable->recv(user, queue, item,
                                                       timeout);
}

int bk_bt_gap_register_callback(bk_bt_gap_cb_t callback) {
  gap = callback;
  return 0;
}
int bk_bt_gap_ssp_confirm_reply(uint8_t address[6], bool accepted) {
  (void)address;
  pairing = accepted ? 1 : -1;
  return 0;
}
int bk_bt_gap_set_local_name(uint8_t* name, uint8_t length) {
  assert(length == 4u && memcmp(name, "Sink", length) == 0);
  return 0;
}
int bk_bt_gap_set_visibility(int connectable, int discoverable) {
  assert(connectable == discoverable);
  visible = connectable != 0;
  return 0;
}
int bk_bt_a2dp_register_callback(bk_a2dp_cb_t callback) {
  events = callback;
  return 0;
}

static void ack_profile(bool stop) {
  assert(events != NULL);
  bk_a2dp_cb_t cb = events;
  if (stop) {
    assert(media == NULL);
    events = NULL;
  }
  bk_a2dp_cb_param_t ack = {.a2dp_prof_stat = {.action = stop, .role = 1}};
  cb(BK_A2DP_PROF_STATE_EVT, &ack);
}

int bk_bt_a2dp_sink_init(uint8_t aac) {
  assert(aac == 0 && !visible);
  if (!defer_start) ack_profile(false);
  return 0;
}
int bk_bt_a2dp_sink_deinit(void) {
  assert(!visible && media == NULL);
  if (!defer_stop) ack_profile(true);
  return 0;
}
int bk_bt_a2dp_sink_disconnect(uint8_t address[6]) {
  rejected = address[0];
  return 0;
}
int bk_bt_a2dp_sink_register_data_callback(bk_bt_sink_data_cb_t callback) {
  if (fail_data_registration && callback != NULL) return -1;
  media = callback;
  return 0;
}

int bk_sbc_decoder_init(sbcdecodercontext_t* decoder) {
  memset(decoder, 0, sizeof(*decoder));
  return 0;
}
int bk_sbc_decoder_deinit(void) { return 0; }
int bk_sbc_decoder_frame_decode(sbcdecodercontext_t* decoder,
                                const uint8_t* encoded, uint32_t size) {
  assert(size == 4u && encoded[0] == 0x9cu);
  decoder->sample_rate = encoded[1] == 48u ? 48000u : 44100u;
  decoder->pcm_length = 128u;
  decoder->channel_number = encoded[2];
  for (unsigned i = 0; i < 128u; ++i) {
    decoder->pcm_sample[i * encoded[2]] = 1200;
    if (encoded[2] == 2) decoder->pcm_sample[i * 2u + 1u] = -400;
  }
  return (int)size;
}

int bk_aud_rsp_init(aud_rsp_cfg_t config) {
  assert(converter_rate == 0u && config.src_ch == 1u &&
         config.dest_rate == 16000u);
  converter_rate = config.src_rate;
  converter_phase = 0u;
  return 0;
}
int bk_aud_rsp_deinit(void) {
  assert(converter_rate != 0u);
  converter_rate = 0u;
  return 0;
}
int bk_aud_rsp_process(int16_t* in, uint32_t* samples, int16_t* out,
                       uint32_t* capacity) {
  uint32_t n = 0u;
  assert(converter_rate != 0u);
  for (uint32_t i = 0; i < *samples; ++i) {
    converter_phase += 16000u;
    if (converter_phase >= converter_rate) {
      converter_phase -= converter_rate;
      assert(n < *capacity);
      out[n++] = in[i];
    }
  }
  *capacity = n;
  return 0;
}

static void link(bk_a2dp_cb_t cb, uint8_t peer,
                 bk_a2dp_connection_state_t state) {
  bk_a2dp_cb_param_t event = {
      .conn_state = {.remote_bda = {peer}, .state = state}};
  cb(BK_A2DP_CONNECTION_STATE_EVT, &event);
}
static void config(uint8_t peer, unsigned rate, uint8_t channels) {
  bk_a2dp_cb_param_t event = {
      .audio_cfg = {.remote_bda = {peer},
                    .mcc = {.cie.sbc_codec = {rate, channels}}}};
  events(BK_A2DP_AUDIO_CFG_EVT, &event);
}
static void playing(uint8_t peer, bool active) {
  bk_a2dp_cb_param_t event = {
      .audio_state = {.remote_bda = {peer},
                      .state = active ? BK_A2DP_AUDIO_STATE_STARTED
                                      : BK_A2DP_AUDIO_STATE_SUSPEND}};
  events(BK_A2DP_AUDIO_STATE_EVT, &event);
}
static h2_pal_bt_audio_sink_status_t status(
    h2_pal_bt_audio_sink_session_t* session,
    h2_pal_bt_audio_sink_state_t expected) {
  h2_pal_bt_audio_sink_status_t result = {0};
  assert(h2_bk_platform_bt_audio_sink()->vtable->get_status(session, &result) ==
         H2_PAL_OK);
  assert(result.state == expected);
  return result;
}

static h2_pal_bt_audio_sink_session_t* open_session(bool convert) {
  const h2_pal_bt_audio_sink_config_t options = {
      .name = "Sink",
      .sample_rate_hz = convert ? 16000u : 0u,
      .channels = convert ? 1u : 0u};
  h2_pal_bt_audio_sink_session_t* session = NULL;
  assert(h2_pal_bt_audio_sink_open(h2_bk_platform_bt_audio_sink(), &options,
                                   &session) == H2_PAL_OK);
  h2_pal_bt_audio_sink_session_t* competitor = NULL;
  assert(h2_pal_bt_audio_sink_open(h2_bk_platform_bt_audio_sink(), &options,
                                   &competitor) == H2_PAL_ERR_BUSY);
  return session;
}

static void test_connection_and_pcm(bool convert) {
  const h2_pal_bt_audio_sink_vtable_t* api =
      h2_bk_platform_bt_audio_sink()->vtable;
  h2_pal_bt_audio_sink_session_t* session = open_session(convert);
  assert(api->start(session, 100u) == H2_PAL_OK);
  status(session, H2_PAL_BT_AUDIO_SINK_READY);
  bk_bt_gap_cb_param_t request = {.cfm_req = {.bda = {1}}};
  gap(BK_BT_GAP_CFM_REQ_EVT, &request);
  assert(pairing == -1);
  link(events, 2, BK_A2DP_CONNECTION_STATE_CONNECTED);
  assert(rejected == 2u);
  assert(api->set_admission(session, true) == H2_PAL_OK && visible);
  gap(BK_BT_GAP_CFM_REQ_EVT, &request);
  assert(pairing == 1);
  link(events, 1, BK_A2DP_CONNECTION_STATE_CONNECTED);
  link(events, 3, BK_A2DP_CONNECTION_STATE_CONNECTED);
  assert(rejected == 3u);
  link(events, 3, BK_A2DP_CONNECTION_STATE_DISCONNECTED);
  playing(1, true);
  status(session, H2_PAL_BT_AUDIO_SINK_CONNECTED);
  for (unsigned test = 0; test < 4; ++test) {
    const uint8_t khz = test < 2u ? 48u : 44u;
    const uint32_t rate = khz == 48u ? 48000u : 44100u;
    const uint8_t channels = (test % 2u) + 1u;
    config(1, rate, channels);
    const h2_pal_bt_audio_sink_status_t source =
        status(session, H2_PAL_BT_AUDIO_SINK_STREAMING);
    assert(source.source_rate_hz == rate && source.source_channels == channels);
    const uint8_t packet[] = {1, 0x9c, khz, channels, 0};
    unsigned samples = 0;
    for (unsigned i = 0; i < 8u; ++i) {
      media(packet, sizeof(packet));
      int16_t pcm[256] = {0};
      h2_audio_frame_t frame = {.data = pcm, .capacity = sizeof(pcm)};
      uint32_t generation = 0;
      assert(api->read_pcm(session, &frame, &generation, 1000u) == H2_PAL_OK);
      assert(generation == source.generation &&
             frame.sample_format == H2_AUDIO_SAMPLE_S16LE);
      assert(frame.channels == (convert ? 1u : channels));
      assert(frame.sample_rate_hz == (convert ? 16000u : rate));
      assert(pcm[0] == (convert && channels == 2 ? 400 : 1200));
      if (!convert && channels == 2) assert(pcm[1] == -400);
      samples += frame.samples_per_channel;
    }
    assert(samples == (convert ? (8u * 128u * 16000u) / rate : 8u * 128u));
    atomic_store(&force_queue_full, true);
    media(packet, sizeof(packet));
    assert(status(session, H2_PAL_BT_AUDIO_SINK_STREAMING).generation !=
           source.generation);
  }
  playing(1, false);
  status(session, H2_PAL_BT_AUDIO_SINK_CONNECTED);
  link(events, 1, BK_A2DP_CONNECTION_STATE_DISCONNECTED);
  playing(1, false);
  playing(1, true);
  config(1, 48000u, 2u);
  assert(status(session, H2_PAL_BT_AUDIO_SINK_READY).source_rate_hz == 0u);
  link(events, 4, BK_A2DP_CONNECTION_STATE_CONNECTED);
  link(events, 1, BK_A2DP_CONNECTION_STATE_DISCONNECTED);
  status(session, H2_PAL_BT_AUDIO_SINK_CONNECTED);
  assert(api->stop(session, 100u) == H2_PAL_OK);
  assert(converter_rate == 0u && !visible);
  assert(api->close(session) == H2_PAL_OK);
}

static void reader(void* user) {
  uint32_t generation = 0;
  int16_t pcm[256];
  h2_audio_frame_t frame = {.data = pcm, .capacity = sizeof(pcm)};
  assert(h2_bk_platform_bt_audio_sink()->vtable->read_pcm(
             user, &frame, &generation, 2000u) == H2_PAL_ERR_CLOSED);
  assert(frame.bytes == 0u);
}

static void test_partial_start_and_stop(void) {
  const h2_pal_bt_audio_sink_vtable_t* api =
      h2_bk_platform_bt_audio_sink()->vtable;
  h2_pal_bt_audio_sink_session_t* session = open_session(false);
  defer_start = true;
  assert(api->start(session, 0u) == H2_PAL_ERR_TIMEOUT);
  assert(api->stop(session, 0u) == H2_PAL_ERR_TIMEOUT);
  assert(api->close(session) == H2_PAL_ERR_BUSY);
  ack_profile(false);
  defer_start = false;
  assert(api->stop(session, 100u) == H2_PAL_OK);
  assert(api->close(session) == H2_PAL_OK);

  session = open_session(false);
  fail_data_registration = true;
  assert(api->start(session, 100u) == H2_PAL_ERR_IO);
  assert(api->close(session) == H2_PAL_ERR_BUSY);
  assert(api->stop(session, 100u) == H2_PAL_OK);
  assert(api->close(session) == H2_PAL_OK);
  fail_data_registration = false;

  session = open_session(false);
  assert(api->start(session, 100u) == H2_PAL_OK);
  assert(api->set_admission(session, true) == H2_PAL_OK);
  const bk_bt_sink_data_cb_t previous_media = media;
  const bk_a2dp_cb_t previous_events = events;
  h2_pal_task_t* task = NULL;
  assert(h2_pal_task_start(h2_bk_platform_task_api(), NULL, reader, session,
                           &task) == H2_PAL_OK);
  for (unsigned i = 0; i < 100u && !atomic_load(&read_waiting); ++i)
    assert(h2_pal_time_sleep_ms(h2_bk_platform_time_api(), 1u) == H2_PAL_OK);
  assert(atomic_load(&read_waiting));
  defer_stop = true;
  assert(api->stop(session, 0u) == H2_PAL_ERR_TIMEOUT);
  assert(!visible && media == NULL);
  const uint8_t late[] = {1, 0x9c, 48, 2, 0};
  previous_media(late, sizeof(late));
  link(previous_events, 1, BK_A2DP_CONNECTION_STATE_CONNECTED);
  assert(api->close(session) == H2_PAL_ERR_BUSY);
  assert(h2_pal_task_join(h2_bk_platform_task_api(), task) == H2_PAL_OK);
  status(session, H2_PAL_BT_AUDIO_SINK_READY);
  ack_profile(true);
  assert(api->stop(session, 100u) == H2_PAL_OK);
  assert(api->close(session) == H2_PAL_OK);
  previous_media(late, sizeof(late));
  link(previous_events, 1, BK_A2DP_CONNECTION_STATE_CONNECTED);
  defer_stop = false;

  session = open_session(false);
  assert(api->start(session, 100u) == H2_PAL_OK);
  int16_t data[256];
  h2_audio_frame_t frame = {.data = data, .capacity = sizeof(data)};
  uint32_t generation = 0;
  status(session, H2_PAL_BT_AUDIO_SINK_READY);
  assert(api->read_pcm(session, &frame, &generation, 0u) ==
         H2_PAL_ERR_WOULD_BLOCK);
  assert(api->stop(session, 100u) == H2_PAL_OK);
  assert(api->close(session) == H2_PAL_OK);
}

static void send_packet(void* user) {
  (void)user;
  const uint8_t packet[] = {1, 0x9c, 48, 2, 0};
  media(packet, sizeof(packet));
}

static void test_inflight_callback(void) {
  const h2_pal_bt_audio_sink_vtable_t* api =
      h2_bk_platform_bt_audio_sink()->vtable;
  h2_pal_bt_audio_sink_session_t* session = open_session(false);
  assert(api->start(session, 100u) == H2_PAL_OK);
  assert(api->set_admission(session, true) == H2_PAL_OK);
  link(events, 1, BK_A2DP_CONNECTION_STATE_CONNECTED);
  config(1, 48000u, 2u);
  playing(1, true);
  atomic_store(&hold_send, true);
  h2_pal_task_t* task = NULL;
  assert(h2_pal_task_start(h2_bk_platform_task_api(), NULL, send_packet, NULL,
                           &task) == H2_PAL_OK);
  for (unsigned i = 0; i < 100u && !atomic_load(&send_waiting); ++i)
    assert(h2_pal_time_sleep_ms(h2_bk_platform_time_api(), 1u) == H2_PAL_OK);
  assert(atomic_load(&send_waiting));
  assert(api->stop(session, 0u) == H2_PAL_ERR_TIMEOUT);
  assert(media == NULL && events == NULL);
  assert(api->close(session) == H2_PAL_ERR_BUSY);
  atomic_store(&hold_send, false);
  assert(h2_pal_task_join(h2_bk_platform_task_api(), task) == H2_PAL_OK);
  assert(api->stop(session, 100u) == H2_PAL_OK);
  assert(api->close(session) == H2_PAL_OK);
}

int main(void) {
  queue_api = *h2_desktop_platform_queue_api();
  queue_vtable = *queue_api.vtable;
  queue_vtable.send = fake_send;
  queue_vtable.recv = watch_recv;
  queue_api.vtable = &queue_vtable;
  test_connection_and_pcm(false);
  test_connection_and_pcm(true);
  test_partial_start_and_stop();
  test_inflight_callback();
  return 0;
}
