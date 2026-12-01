#ifndef H2_BK_BT_AUDIO_SINK_TEST_SDK_H
#define H2_BK_BT_AUDIO_SINK_TEST_SDK_H

#include <stdbool.h>

#include "os/h2_pal_queue.h"
#include "os/h2_pal_task.h"
#include "os/h2_pal_time.h"

const h2_pal_queue_api_t* h2_bk_platform_queue_api(void);
const h2_pal_task_api_t* h2_bk_platform_task_api(void);
const h2_pal_time_api_t* h2_bk_platform_time_api(void);

typedef enum {
  BK_A2DP_CONNECTION_STATE_DISCONNECTED,
  BK_A2DP_CONNECTION_STATE_CONNECTING,
  BK_A2DP_CONNECTION_STATE_CONNECTED,
} bk_a2dp_connection_state_t;
typedef enum {
  BK_A2DP_AUDIO_STATE_SUSPEND,
  BK_A2DP_AUDIO_STATE_STARTED,
} bk_a2dp_audio_state_t;
typedef enum {
  BK_A2DP_CONNECTION_STATE_EVT,
  BK_A2DP_AUDIO_STATE_EVT,
  BK_A2DP_AUDIO_CFG_EVT,
  BK_A2DP_PROF_STATE_EVT,
} bk_a2dp_cb_event_t;
enum { BK_A2DP_CODEC_TYPE_SBC = 0 };

typedef struct {
  int type;
  struct {
    struct {
      uint32_t sample_rate;
      uint8_t channels;
    } sbc_codec;
  } cie;
} bk_a2dp_mcc_t;

typedef union {
  struct {
    bk_a2dp_connection_state_t state;
    uint8_t remote_bda[6];
  } conn_state;
  struct {
    bk_a2dp_audio_state_t state;
    uint8_t remote_bda[6];
  } audio_state;
  struct {
    bk_a2dp_mcc_t mcc;
    uint8_t remote_bda[6];
  } audio_cfg;
  struct {
    uint8_t action, role, status;
  } a2dp_prof_stat;
} bk_a2dp_cb_param_t;

typedef void (*bk_a2dp_cb_t)(bk_a2dp_cb_event_t event,
                             bk_a2dp_cb_param_t* param);
typedef void (*bk_bt_sink_data_cb_t)(const uint8_t* pcm, uint16_t bytes);
typedef enum { BK_BT_GAP_CFM_REQ_EVT } bk_gap_bt_cb_event_t;
typedef struct {
  struct {
    uint8_t bda[6];
  } cfm_req;
} bk_bt_gap_cb_param_t;
typedef void (*bk_bt_gap_cb_t)(bk_gap_bt_cb_event_t event,
                               bk_bt_gap_cb_param_t* param);

enum { BK_BT_NON_CONNECTABLE, BK_BT_CONNECTABLE };
enum { BK_BT_NON_DISCOVERABLE, BK_BT_DISCOVERABLE };

int bk_bt_gap_register_callback(bk_bt_gap_cb_t callback);
int bk_bt_gap_ssp_confirm_reply(uint8_t address[6], bool accepted);
int bk_bt_gap_set_local_name(uint8_t* name, uint8_t length);
int bk_bt_gap_set_visibility(int connectable, int discoverable);
int bk_bt_a2dp_register_callback(bk_a2dp_cb_t callback);
int bk_bt_a2dp_sink_init(uint8_t aac);
int bk_bt_a2dp_sink_deinit(void);
int bk_bt_a2dp_sink_disconnect(uint8_t address[6]);
int bk_bt_a2dp_sink_register_data_callback(bk_bt_sink_data_cb_t callback);

typedef struct {
  uint32_t sample_rate;
  uint16_t pcm_length;
  uint8_t channel_number;
  int16_t pcm_sample[256];
} sbcdecodercontext_t;
int bk_sbc_decoder_init(sbcdecodercontext_t* decoder);
int bk_sbc_decoder_deinit(void);
int bk_sbc_decoder_frame_decode(sbcdecodercontext_t* decoder,
                                const uint8_t* encoded, uint32_t size);

typedef struct {
  uint32_t src_rate, src_ch, src_bits, dest_rate, dest_ch, dest_bits,
      complexity;
} aud_rsp_cfg_t;
int bk_aud_rsp_init(aud_rsp_cfg_t config);
int bk_aud_rsp_deinit(void);
int bk_aud_rsp_process(int16_t* in, uint32_t* samples, int16_t* out,
                       uint32_t* capacity);

#endif
