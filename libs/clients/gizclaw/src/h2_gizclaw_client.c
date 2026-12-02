#include "h2_gizclaw_local_internal.h"
#include "h2_gizclaw_client.h"
#include "h2_atomic.h"
#include "h2_gizclaw_internal.h"
#include "h2_gizclaw_mhs_internal.h"

#include "gzc.h"
#include "gzc_rpc_frame.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct h2_gizclaw_pending_provider {
  gzc_rtc_channel_t* channel;
  h2_gizclaw_rpc_deferred_response_t deferred;
  uint64_t deadline_ms;
} h2_gizclaw_pending_provider_t;

#define H2_GIZCLAW_RETIRED_STREAM_COUNT 32u

#define H2_GIZCLAW_ASSERT_RPC_METHOD(h2_name, gzc_name) \
  _Static_assert((int)(h2_name) == (int)(gzc_name),     \
                 "GizClaw RPC method registry drift: " #h2_name)
#define H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(name)       \
  H2_GIZCLAW_ASSERT_RPC_METHOD(H2_GIZCLAW_RPC_##name, \
                               gizclaw_rpc_v1_RpcMethod_RPC_METHOD_##name)

H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(ALL_PING);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(ALL_SPEED_TEST_RUN);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_INFO_GET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_INFO_PUT);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_RUNTIME_GET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_RUNTIME_PUT);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_RUN_WORKSPACE_GET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_RUN_WORKSPACE_SET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_RUN_WORKSPACE_RELOAD);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_RUN_STOP);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_RUN_WORKSPACE_RELOAD_WITH_OPTIONS);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FIRMWARE_GET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_WORKSPACE_LIST);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_WORKSPACE_GET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_WORKSPACE_CREATE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_WORKSPACE_PUT);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_WORKSPACE_PARAMETERS_SET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_WORKSPACE_DELETE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_WORKSPACE_HISTORY_LIST);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_WORKSPACE_HISTORY_GET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_WORKSPACE_HISTORY_AUDIO_DOWNLOAD);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_WORKFLOW_LIST);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_WORKFLOW_GET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_CONTACT_LIST);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_CONTACT_GET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_CONTACT_CREATE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_CONTACT_PUT);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_CONTACT_DELETE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_INVITE_TOKEN_GET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_INVITE_TOKEN_CREATE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_INVITE_TOKEN_CLEAR);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_ADD);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_LIST);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_DELETE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_GROUP_LIST);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_GROUP_GET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_GROUP_CREATE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_GROUP_PUT);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_GROUP_DELETE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_GROUP_INVITE_TOKEN_GET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_GROUP_INVITE_TOKEN_CREATE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_GROUP_INVITE_TOKEN_CLEAR);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_GROUP_JOIN);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_GROUP_MEMBERS_LIST);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_GROUP_MEMBERS_ADD);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_GROUP_MEMBERS_PUT);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_GROUP_MEMBERS_DELETE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_INFO_GET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_REGISTER);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_SPEECH_TRANSCRIBE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_SPEECH_SYNTHESIZE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_PEER_DELETE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_SPEECH_EXTRACT);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_WORKSPACE_PARAMETERS_SET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_APP_CONFIG_LIST);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_APP_CONFIG_GET);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_PING);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_FRIEND_GROUP_PING);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(SERVER_PROFILE_GET);

H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(CLIENT_MHS_V0_READ);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(CLIENT_MHS_V0_WRITE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(CLIENT_TOOL_V0_INVOKE);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(CLIENT_TOOL_V0_LIST);
H2_GIZCLAW_ASSERT_RPC_METHOD_SAME(CLIENT_RPC_METHODS_LIST);

#define H2_GIZCLAW_ASSERT_TOOL(name)                                    \
  _Static_assert((int)H2_GIZCLAW_TOOL_##name ==                         \
                     (int)gizclaw_rpc_v1_ClientTool_CLIENT_TOOL_##name, \
                 "ClientTool registry drift")
H2_GIZCLAW_ASSERT_TOOL(INFO_GET);
H2_GIZCLAW_ASSERT_TOOL(IDENTIFIERS_GET);
H2_GIZCLAW_ASSERT_TOOL(DEVICE_STATUS_GET);
H2_GIZCLAW_ASSERT_TOOL(DEVICE_REBOOT);
H2_GIZCLAW_ASSERT_TOOL(DEVICE_FACTORY_RESET);
H2_GIZCLAW_ASSERT_TOOL(DEVICE_FIND);
H2_GIZCLAW_ASSERT_TOOL(SOUND_PLAY);
H2_GIZCLAW_ASSERT_TOOL(WIFI_SCAN);
H2_GIZCLAW_ASSERT_TOOL(WIFI_CONNECT);
H2_GIZCLAW_ASSERT_TOOL(WIFI_SAVED_LIST);
H2_GIZCLAW_ASSERT_TOOL(WIFI_SAVED_FORGET);
H2_GIZCLAW_ASSERT_TOOL(FIRMWARE_UPDATE);
H2_GIZCLAW_ASSERT_TOOL(AUDIOPLAYER_GET);
H2_GIZCLAW_ASSERT_TOOL(AUDIOPLAYER_PLAY);
H2_GIZCLAW_ASSERT_TOOL(AUDIOPLAYER_STOP);
H2_GIZCLAW_ASSERT_TOOL(AUDIOPLAYER_MODE_SET);
H2_GIZCLAW_ASSERT_TOOL(AUDIOPLAYER_PLAYLIST_GET);
H2_GIZCLAW_ASSERT_TOOL(AUDIOPLAYER_PLAYLIST_SET);
H2_GIZCLAW_ASSERT_TOOL(AUDIOPLAYER_PLAYLIST_APPEND);
H2_GIZCLAW_ASSERT_TOOL(RUN_WORKSPACE_SET);
H2_GIZCLAW_ASSERT_TOOL(SOCIAL_PING);
H2_GIZCLAW_ASSERT_TOOL(LUA_APP_LIST);
H2_GIZCLAW_ASSERT_TOOL(LUA_APP_INSTALL);
H2_GIZCLAW_ASSERT_TOOL(LUA_APP_RUN);
H2_GIZCLAW_ASSERT_TOOL(LUA_APP_UNINSTALL);
H2_GIZCLAW_ASSERT_TOOL(CONTENT_AGE_GET);
H2_GIZCLAW_ASSERT_TOOL(CONTENT_AGE_SET);
H2_GIZCLAW_ASSERT_TOOL(DEVICE_FEATURES_GET);
H2_GIZCLAW_ASSERT_TOOL(DEVICE_FEATURE_SET);
H2_GIZCLAW_ASSERT_TOOL(USAGE_TIME_GET);
H2_GIZCLAW_ASSERT_TOOL(USAGE_TIME_SET);
H2_GIZCLAW_ASSERT_TOOL(AI_SAFETY_GET);
H2_GIZCLAW_ASSERT_TOOL(AI_SAFETY_SET);
H2_GIZCLAW_ASSERT_TOOL(MANAGEMENT_PASSWORD_GET);
H2_GIZCLAW_ASSERT_TOOL(MANAGEMENT_PASSWORD_SET);
H2_GIZCLAW_ASSERT_TOOL(MANAGEMENT_PASSWORD_RESET);
#undef H2_GIZCLAW_ASSERT_TOOL

#define H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(name)                           \
  _Static_assert((int)(H2_GIZCLAW_RPC_ERROR_##name) ==                    \
                     (int)(gizclaw_rpc_v1_StatusCode_STATUS_CODE_##name), \
                 "GizClaw RPC status code drift: " #name)
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(OK);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(CANCELLED);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(UNKNOWN);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(INVALID_ARGUMENT);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(DEADLINE_EXCEEDED);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(NOT_FOUND);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(ALREADY_EXISTS);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(PERMISSION_DENIED);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(RESOURCE_EXHAUSTED);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(FAILED_PRECONDITION);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(ABORTED);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(OUT_OF_RANGE);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(UNIMPLEMENTED);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(INTERNAL);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(UNAVAILABLE);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(DATA_LOSS);
H2_GIZCLAW_ASSERT_RPC_STATUS_SAME(UNAUTHENTICATED);
#undef H2_GIZCLAW_ASSERT_RPC_METHOD_SAME
#undef H2_GIZCLAW_ASSERT_RPC_METHOD

#define H2_GIZCLAW_LOCAL_CHANNEL_LABEL_CAPACITY 64u

typedef struct h2_gizclaw_local_channel_state {
  bool create_in_progress;
  gzc_str_t create_label;
  bool create_ordered;
  bool create_reliable;
  bool ready;
  h2_pal_webrtc_peer_t* peer;
  h2_pal_webrtc_channel_t* channel;
  h2_pal_webrtc_channel_info_t info;
  h2_pal_webrtc_channel_state_t state;
  char label[H2_GIZCLAW_LOCAL_CHANNEL_LABEL_CAPACITY];
  bool has_info;
} h2_gizclaw_local_channel_state_t;

typedef struct h2_gizclaw_provider_completion {
  gzc_rtc_channel_t* channel;
  h2_gizclaw_rpc_response_complete_fn callback;
  void* user;
  bool local_closed;
  bool peer_closed;
  bool failed;
  bool response_sent;
  uint64_t deadline_ms;
  uint8_t frame_header[4];
  size_t header_used;
  size_t payload_remaining;
} h2_gizclaw_provider_completion_t;

typedef struct h2_gizclaw_local_channel {
  struct h2_gizclaw_local_channel* next;
  h2_atomic_ptr_t live_channel;
  gzc_rtc_channel_t* channel;
  bool write_blocked;
  bool close_requested;
} h2_gizclaw_local_channel_t;

typedef struct h2_gizclaw_tool_binding {
  h2_gizclaw_client_t* client;
  const h2_gizclaw_tool_handler_t* handler;
} h2_gizclaw_tool_binding_t;

struct h2_gizclaw_client {
  struct h2_gizclaw_client* next_client;
  h2_gizclaw_config_t config;
  gzc_tool_handler_t tools[H2_GIZCLAW_TOOL_MANAGEMENT_PASSWORD_RESET];
  h2_gizclaw_service_t* local_service;
  h2_gizclaw_tool_binding_t
      tool_bindings[H2_GIZCLAW_TOOL_MANAGEMENT_PASSWORD_RESET];
  gzc_platform_t platform;
  gzc_platform_crypto_t crypto;
  gzc_http_vtable_t http;
  gzc_webrtc_vtable_t webrtc;
  gzc_webrtc_media_vtable_t media;
  gzc_webrtc_callbacks_t gzc_callbacks;
  gzc_rtc_opus_frame_cb opus_frame_callback;
  void* opus_frame_callback_user;
  gzc_rtc_peer_t* opus_frame_peer;
  h2_atomic_ptr_t local_channels;
  gzc_rtc_channel_t* remote_service_channels[GZC_RPC_MAX_INBOUND_CHANNELS];
  bool remote_channel_write_blocked[GZC_RPC_MAX_INBOUND_CHANNELS];
  h2_pal_webrtc_peer_t* webrtc_peer;
  h2_gizclaw_local_channel_state_t local_channel_state;
  gzc_rtc_channel_t* provider_channel;
  h2_gizclaw_provider_completion_t
      provider_completions[GZC_RPC_MAX_INBOUND_CHANNELS];
  gzc_client_t* gzc;
  h2_gizclaw_pending_provider_t pending_providers[GZC_RPC_MAX_INBOUND_CHANNELS];
  gzc_event_stream_t* events;
  h2_gizclaw_conversation_t* active_conversation;
  h2_gizclaw_client_event_sink_fn event_handler;
  void* event_handler_user;
  h2_gizclaw_client_downlink_stream_fn downlink_stream;
  void* downlink_stream_user;
  bool pending_client_event;
  h2_gizclaw_client_event_t client_event;
  char event_workspace_name[sizeof(
      ((gzc_peer_event_t*)0)
          ->payload.workspace_history_updated.workspace_name)];
  uint64_t next_conversation_stream_sequence;
  /* Bound memory while retaining several rounds of delayed reply boundaries. */
  char retired_streams[H2_GIZCLAW_RETIRED_STREAM_COUNT]
                      [H2_GIZCLAW_CONVERSATION_STREAM_ID_MAX_BYTES + 1u];
  size_t retired_stream_next;
  bool terminal_closed;
  /* Channel messages and media frames received on the Peer. A request that
   * times out while this stays unchanged saw the Peer deliver nothing. */
  uint32_t inbound_count;
  bool peer_unresponsive;
};

struct h2_gizclaw_rpc_request {
  const h2_pal_mem_api_t* allocator;
  h2_gizclaw_client_t* client;
  gzc_rpc_request_t* gzc;
  h2_gizclaw_rpc_stream_fn on_stream_event;
  void* stream_user;
  bool saw_stream_response;
  h2_pal_result_t stream_error;
  bool completion_notified;
  int completion_status;
  bool sdk_error_seen;
  int sdk_error;
  h2_gizclaw_rpc_complete_fn on_complete;
  void* complete_user;
  uint32_t inbound_at_start;
};

static h2_gizclaw_client_t* s_clients;

#if defined(H2_GIZCLAW_TESTING)
static h2_gizclaw_client_t* s_test_webrtc_client;
#endif

h2_pal_result_t h2_gizclaw_result_from_gzc(int result);
static int rpc_record_sdk_result(h2_gizclaw_rpc_request_t* request, int rc);

static void h2_gizclaw_rpc_complete(void* user, gzc_rpc_request_t* gzc,
                                    int status) {
  h2_gizclaw_rpc_request_t* request = user;
  if (request == NULL || request->gzc != gzc) return;
  request->completion_status = status;
  request->completion_notified = true;
  /* ICE keepalives can keep answering after DTLS/SCTP and media stop, so the
   * Peer state never changes. A request that used its whole deadline while
   * nothing at all arrived is the evidence that the transport is dead. */
  if (status == GZC_ERR_TIMEOUT && request->client != NULL &&
      request->client->inbound_count == request->inbound_at_start)
    request->client->peer_unresponsive = true;
  if (request->on_complete != NULL)
    request->on_complete(request->complete_user,
                         h2_gizclaw_result_from_gzc(status));
}

static h2_gizclaw_client_t* h2_gizclaw_client_for_peer(gzc_rtc_peer_t* peer) {
  if (peer == NULL) {
    return NULL;
  }
  for (h2_gizclaw_client_t* client = s_clients; client != NULL;
       client = client->next_client) {
    if (client->webrtc_peer == (h2_pal_webrtc_peer_t*)peer) {
      return client;
    }
  }
#if defined(H2_GIZCLAW_TESTING)
  return s_test_webrtc_client;
#else
  return NULL;
#endif
}

#if defined(H2_GIZCLAW_TESTING)
static h2_gizclaw_test_event_send_fn s_test_event_send;
static h2_gizclaw_test_event_read_fn s_test_event_read;
static h2_gizclaw_test_event_close_fn s_test_event_close;
static void* s_test_event_user;
static h2_gizclaw_test_packet_read_fn s_test_packet_read;
static void* s_test_packet_read_user;
static h2_gizclaw_test_client_poll_fn s_test_client_poll;
static void* s_test_client_poll_user;
#endif

const h2_pal_mem_api_t* h2_gizclaw_client_allocator_internal(
    h2_gizclaw_client_t* client) {
  return client != NULL ? client->config.allocator : NULL;
}

int h2_gizclaw_client_monotonic_ms_internal(h2_gizclaw_client_t* client,
                                            uint64_t* out_ms) {
  if (client == NULL || out_ms == NULL) return H2_PAL_ERR_INVALID_ARG;
  return h2_pal_time_get_monotonic_ms(client->config.time, out_ms);
}

gzc_client_t* h2_gizclaw_client_gzc_internal(h2_gizclaw_client_t* client) {
  return client != NULL ? client->gzc : NULL;
}

int h2_gizclaw_event_stream_send_internal(gzc_event_stream_t* stream,
                                          const gzc_peer_event_t* event) {
#if defined(H2_GIZCLAW_TESTING)
  if (s_test_event_send != NULL) {
    return s_test_event_send(s_test_event_user, stream, event);
  }
#endif
  return gzc_event_stream_send(stream, event);
}

int h2_gizclaw_event_stream_read_internal(gzc_event_stream_t* stream,
                                          int timeout_ms,
                                          gzc_peer_event_t* out_event) {
#if defined(H2_GIZCLAW_TESTING)
  if (s_test_event_read != NULL) {
    return s_test_event_read(s_test_event_user, stream, timeout_ms, out_event);
  }
#endif
  return gzc_event_stream_read(stream, timeout_ms, out_event);
}

int h2_gizclaw_client_read_packet_internal(gzc_client_t* client, int timeout_ms,
                                           uint8_t* out_protocol,
                                           gzc_buf_t* out_payload) {
#if defined(H2_GIZCLAW_TESTING)
  if (s_test_packet_read != NULL) {
    return s_test_packet_read(s_test_packet_read_user, client, timeout_ms,
                              out_protocol, out_payload);
  }
#endif
  return gzc_client_read_packet(client, timeout_ms, out_protocol, out_payload);
}

static void h2_gizclaw_event_stream_close_internal(gzc_event_stream_t* stream) {
  if (stream == NULL) {
    return;
  }
#if defined(H2_GIZCLAW_TESTING)
  if (s_test_event_close != NULL) {
    s_test_event_close(s_test_event_user, stream);
    return;
  }
#endif
  gzc_event_stream_close(stream);
}

bool h2_gizclaw_client_stream_retired_internal(
    const h2_gizclaw_client_t* client, const char* stream_id) {
  if (client == NULL || stream_id == NULL || stream_id[0] == '\0') return false;
  for (size_t i = 0u; i < H2_GIZCLAW_RETIRED_STREAM_COUNT; ++i) {
    const size_t len = strlen(client->retired_streams[i]);
    if (len != 0u && strncmp(stream_id, client->retired_streams[i], len) == 0 &&
        (stream_id[len] == '\0' || stream_id[len] == ':'))
      return true;
  }
  return false;
}

void h2_gizclaw_client_retire_stream_internal(h2_gizclaw_client_t* client,
                                              const char* stream_id) {
  if (client == NULL || stream_id == NULL || stream_id[0] == '\0' ||
      h2_gizclaw_client_stream_retired_internal(client, stream_id))
    return;
  const size_t capacity = sizeof(client->retired_streams[0]);
  const size_t len = strlen(stream_id);
  if (len >= capacity) return;
  memcpy(client->retired_streams[client->retired_stream_next], stream_id,
         len + 1u);
  client->retired_stream_next =
      (client->retired_stream_next + 1u) % H2_GIZCLAW_RETIRED_STREAM_COUNT;
}

int h2_gizclaw_client_conversation_acquire_internal(
    h2_gizclaw_client_t* client, h2_gizclaw_conversation_t* conversation,
    gzc_event_stream_t** out_events, uint64_t* out_stream_sequence) {
  if (client == NULL || conversation == NULL || out_events == NULL ||
      out_stream_sequence == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  *out_events = NULL;
  *out_stream_sequence = 0u;
  if (client->gzc == NULL || client->events == NULL) {
    return H2_PAL_ERR_CLOSED;
  }
  if (client->active_conversation != NULL ||
      client->next_conversation_stream_sequence == 0u) {
    return H2_PAL_ERR_INVALID_STATE;
  }
  client->active_conversation = conversation;
  *out_events = client->events;
  *out_stream_sequence = client->next_conversation_stream_sequence++;
  return H2_PAL_OK;
}

bool h2_gizclaw_client_conversation_active_internal(
    const h2_gizclaw_client_t* client,
    const h2_gizclaw_conversation_t* conversation) {
  return client != NULL && conversation != NULL && client->events != NULL &&
         client->active_conversation == conversation;
}

void h2_gizclaw_client_conversation_release_internal(
    h2_gizclaw_client_t* client, h2_gizclaw_conversation_t* conversation) {
  if (client != NULL && client->active_conversation == conversation) {
    client->active_conversation = NULL;
  }
}

static void h2_gizclaw_release_event_handle(h2_gizclaw_client_t* client) {
  if (client == NULL) {
    return;
  }
  if (client->active_conversation != NULL) {
    h2_gizclaw_conversation_invalidate_internal(client->active_conversation);
  }
  client->active_conversation = NULL;
  memset(client->retired_streams, 0, sizeof(client->retired_streams));
  client->retired_stream_next = 0u;
  client->pending_client_event = false;
  if (client->events != NULL) {
    h2_gizclaw_event_stream_close_internal(client->events);
    client->events = NULL;
  }
}

void h2_gizclaw_client_event_failure_internal(
    h2_gizclaw_client_t* client, h2_gizclaw_conversation_t* conversation) {
  if (client == NULL || client->active_conversation != conversation) {
    return;
  }
  client->terminal_closed = true;
  h2_gizclaw_release_event_handle(client);
}

void h2_gizclaw_client_event_stream_failure_internal(
    h2_gizclaw_client_t* client) {
  if (client == NULL) return;
  client->terminal_closed = true;
  h2_gizclaw_release_event_handle(client);
}

static int dispatch_pending_client_event(h2_gizclaw_client_t* client,
                                         h2_gizclaw_client_event_fn on_event,
                                         void* event_user) {
  h2_pal_result_t rc = H2_PAL_OK;
  if (on_event != NULL)
    on_event(event_user, &client->client_event);
  else if (client->event_handler != NULL)
    rc = client->event_handler(client->event_handler_user,
                               &client->client_event);
  if (rc == H2_PAL_ERR_WOULD_BLOCK || rc == H2_PAL_ERR_TIMEOUT)
    return H2_PAL_ERR_WOULD_BLOCK;
  client->pending_client_event = false;
  if (rc != H2_PAL_OK) h2_gizclaw_client_event_stream_failure_internal(client);
  return rc;
}

int h2_gizclaw_client_dispatch_event(h2_gizclaw_client_t* client,
                                     int timeout_ms,
                                     h2_gizclaw_client_event_fn on_event,
                                     void* event_user) {
  if (client == NULL || timeout_ms < 0) return H2_PAL_ERR_INVALID_ARG;
  if (client->terminal_closed || client->events == NULL)
    return H2_PAL_ERR_CLOSED;
  if (client->pending_client_event)
    return dispatch_pending_client_event(client, on_event, event_user);
  if (client->active_conversation != NULL &&
      h2_gizclaw_conversation_has_pending_peer_event_internal(
          client->active_conversation)) {
    return H2_PAL_ERR_WOULD_BLOCK;
  }
  gzc_peer_event_t peer_event = gizclaw_events_v1_PeerEvent_init_zero;
  const int rc = h2_gizclaw_event_stream_read_internal(client->events,
                                                       timeout_ms, &peer_event);
  if (rc != GZC_OK) {
    if (rc != GZC_ERR_TIMEOUT && rc != GZC_ERR_WOULD_BLOCK) {
      /* The Event stream is gone for this connection; say why. */
      char message[96];
      (void)snprintf(message, sizeof(message),
                     "event=peer_read_failed gzc_rc=%d active=%d", rc,
                     client->active_conversation != NULL);
      (void)h2_pal_log_write(client->config.log, H2_PAL_LOG_WARN, "gizclaw",
                             message);
      h2_gizclaw_client_event_stream_failure_internal(client);
    }
    return h2_gizclaw_result_from_gzc(rc);
  }
  if (peer_event.type ==
      gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_WORKSPACE_HISTORY_UPDATED) {
    memcpy(client->event_workspace_name,
           peer_event.payload.workspace_history_updated.workspace_name,
           sizeof(client->event_workspace_name));
    client->event_workspace_name[sizeof(client->event_workspace_name) - 1] =
        '\0';
    client->client_event = (h2_gizclaw_client_event_t){
        .kind = H2_GIZCLAW_CLIENT_EVENT_WORKSPACE_HISTORY_UPDATED,
        .workspace_name = {.data = client->event_workspace_name,
                           .len = strlen(client->event_workspace_name)},
        .last_updated_at_unix_ms = peer_event.payload.workspace_history_updated
                                       .last_updated_at_unix_ms,
    };
    client->pending_client_event = true;
    return dispatch_pending_client_event(client, on_event, event_user);
  }
  const bool accepted = client->active_conversation != NULL &&
                        h2_gizclaw_conversation_accepts_peer_event_internal(
                            client->active_conversation, &peer_event);
  if (accepted) {
    h2_gizclaw_conversation_enqueue_peer_event_internal(
        client->active_conversation, &peer_event);
  }
  if (client->downlink_stream != NULL) {
    if (h2_gizclaw_conversation_downstream_audio_bos_internal(
            client->active_conversation, &peer_event))
      client->downlink_stream(client->downlink_stream_user, true,
                              peer_event.payload.bos.stream_id);
    else if (h2_gizclaw_conversation_downstream_audio_eos_internal(
                 client->active_conversation, &peer_event))
      client->downlink_stream(client->downlink_stream_user, false,
                              peer_event.payload.eos.stream_id);
  }
  if (peer_event.type !=
      gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_TEXT_DELTA) {
    char message[H2_PAL_LOG_MESSAGE_MAX];
    const int prefix_len = snprintf(
        message, sizeof(message),
        "event=peer_read type=%d active=%d accepted=%d ", (int)peer_event.type,
        client->active_conversation != NULL, accepted);
    if (prefix_len > 0 && (size_t)prefix_len < sizeof(message) &&
        client->active_conversation != NULL)
      h2_gizclaw_conversation_describe_peer_event_internal(
          client->active_conversation, &peer_event, message + prefix_len,
          sizeof(message) - (size_t)prefix_len);
    /* Downstream audio does not depend on these events; they are only
     * diagnostics. */
    (void)h2_pal_log_write(client->config.log, H2_PAL_LOG_DEBUG, "gizclaw",
                           message);
  }
  return H2_PAL_OK;
}

int h2_gizclaw_client_set_event_handler(
    h2_gizclaw_client_t* client, h2_gizclaw_client_event_sink_fn on_event,
    void* event_user) {
  if (client == NULL) return H2_PAL_ERR_INVALID_ARG;
  client->event_handler = on_event;
  client->event_handler_user = event_user;
  return H2_PAL_OK;
}

void h2_gizclaw_client_set_downlink_stream_internal(
    h2_gizclaw_client_t* client, h2_gizclaw_client_downlink_stream_fn on_stream,
    void* user) {
  if (client == NULL) return;
  client->downlink_stream = on_stream;
  client->downlink_stream_user = user;
}

static bool h2_gizclaw_is_canceled(const h2_gizclaw_client_t* client) {
  return client != NULL && client->config.cancel_requested != NULL &&
         client->config.cancel_requested(client->config.cancel_user);
}

static int h2_gzc_http_canceled(void* user) {
  return h2_gizclaw_is_canceled((const h2_gizclaw_client_t*)user) ? 1 : 0;
}

static gzc_str_t gzc_str_from_h2(h2_gizclaw_str_t str) {
  return gzc_str_from_parts(str.data, str.len);
}

h2_pal_result_t h2_gizclaw_result_from_gzc(int result) {
  switch (result) {
    case GZC_OK:
      return H2_PAL_OK;
    case GZC_ERR_INVALID_ARGUMENT:
      return H2_PAL_ERR_INVALID_ARG;
    case GZC_ERR_NO_MEMORY:
      return H2_PAL_ERR_NO_MEMORY;
    case GZC_ERR_TIMEOUT:
      return H2_PAL_ERR_TIMEOUT;
    case GZC_ERR_CLOSED:
      return H2_PAL_ERR_CLOSED;
    case GZC_ERR_UNSUPPORTED:
      return H2_PAL_ERR_UNSUPPORTED;
    case GZC_ERR_WOULD_BLOCK:
      return H2_PAL_ERR_WOULD_BLOCK;
    case GZC_ERR_CHANNEL_LIMIT:
      return H2_PAL_ERR_BUSY;
    default:
      return H2_PAL_ERR_IO;
  }
}

int h2_gizclaw_provider_result_to_gzc(int result) {
  return result == H2_PAL_ERR_NOT_FOUND || result == H2_PAL_ERR_UNSUPPORTED
             ? GZC_ERR_UNSUPPORTED
             : GZC_ERR_RPC;
}

static h2_gizclaw_provider_completion_t* provider_completion_for_channel(
    h2_gizclaw_client_t* client, gzc_rtc_channel_t* channel) {
  for (size_t i = 0u; i < GZC_RPC_MAX_INBOUND_CHANNELS; ++i) {
    h2_gizclaw_provider_completion_t* entry = &client->provider_completions[i];
    if (entry->callback != NULL && entry->channel == channel) return entry;
  }
  return NULL;
}

/* Observe only bytes accepted by PAL. SDK writes may split frame headers or
 * payloads anywhere; an accepted EOS proves this channel's response finished.
 */
static void provider_completion_sent(h2_gizclaw_provider_completion_t* entry,
                                     const uint8_t* data, size_t len) {
  while (len != 0u) {
    if (entry->payload_remaining != 0u) {
      size_t count =
          len < entry->payload_remaining ? len : entry->payload_remaining;
      entry->payload_remaining -= count;
      data += count;
      len -= count;
      continue;
    }
    entry->frame_header[entry->header_used++] = *data++;
    --len;
    if (entry->header_used == sizeof(entry->frame_header)) {
      entry->payload_remaining = (size_t)entry->frame_header[0] |
                                 ((size_t)entry->frame_header[1] << 8);
      gzc_rpc_frame_t frame;
      if (gzc_rpc_frame_decode(entry->frame_header, sizeof(entry->frame_header),
                               &frame) == GZC_OK &&
          frame.type == GZC_RPC_FRAME_EOS)
        entry->response_sent = true;
      entry->header_used = 0u;
    }
  }
}

static void close_pending_providers(h2_gizclaw_client_t* client,
                                    gzc_rtc_channel_t* channel, int result) {
  for (size_t i = 0u; i < GZC_RPC_MAX_INBOUND_CHANNELS; ++i) {
    h2_gizclaw_pending_provider_t* pending = &client->pending_providers[i];
    if (pending->deferred.close == NULL ||
        (channel != NULL && pending->channel != channel))
      continue;
    h2_gizclaw_rpc_deferred_response_t done = pending->deferred;
    memset(pending, 0, sizeof(*pending));
    done.close(done.user, result);
  }
}

static void dispatch_provider_completions(h2_gizclaw_client_t* client,
                                          int result) {
  uint64_t now = 0u;
  const int clock_result =
      h2_pal_time_get_monotonic_ms(client->config.time, &now);
  for (size_t i = 0u; i < GZC_RPC_MAX_INBOUND_CHANNELS; ++i) {
    h2_gizclaw_provider_completion_t* entry = &client->provider_completions[i];
    const bool expired = clock_result == H2_PAL_OK &&
                         entry->deadline_ms != 0u && now >= entry->deadline_ms;
    if (entry->callback == NULL ||
        (result != H2_PAL_ERR_CLOSED && clock_result == H2_PAL_OK &&
         !entry->failed && !expired &&
         !(entry->local_closed && entry->peer_closed && entry->response_sent)))
      continue;
    const h2_gizclaw_provider_completion_t done = *entry;
    memset(entry, 0, sizeof(*entry));
    const int completion_result =
        result != H2_PAL_ERR_CLOSED && clock_result == H2_PAL_OK &&
                !done.failed && !expired && done.local_closed &&
                done.peer_closed && done.response_sent
            ? H2_PAL_OK
        : result == H2_PAL_ERR_CLOSED ? result
        : clock_result != H2_PAL_OK   ? clock_result
        : expired                     ? H2_PAL_ERR_TIMEOUT
        : result != H2_PAL_OK         ? result
                                      : H2_PAL_ERR_CLOSED;
    done.callback(done.user, completion_result);
  }
}

static int h2_gizclaw_tool_bridge(void* userdata, gzc_str_t request_payload,
                                  gzc_rpc_provider_respond_fn respond,
                                  void* respond_userdata) {
  h2_gizclaw_tool_binding_t* binding = userdata;
  h2_gizclaw_client_t* client = binding->client;
  const h2_gizclaw_tool_handler_t* handler = binding->handler;
  if (!respond) return GZC_ERR_INVALID_ARGUMENT;
  h2_gizclaw_rpc_provider_response_t response = {0};
  gzc_rtc_channel_t* channel = gzc_client_rpc_provider_channel(client->gzc);
  if (channel == NULL) channel = client->provider_channel;
  h2_gizclaw_pending_provider_t* pending = NULL;
  for (size_t i = 0u; i < GZC_RPC_MAX_INBOUND_CHANNELS; ++i)
    if (client->pending_providers[i].deferred.poll != NULL &&
        client->pending_providers[i].channel == channel) {
      pending = &client->pending_providers[i];
      break;
    }
  h2_gizclaw_rpc_deferred_response_t finished = {0};
  int rc;
  if (pending != NULL) {
    uint64_t now = 0u;
    rc = h2_pal_time_get_monotonic_ms(client->config.time, &now);
    if (rc == H2_PAL_OK)
      rc = now >= pending->deadline_ms
               ? H2_PAL_ERR_TIMEOUT
               : pending->deferred.poll(pending->deferred.user, &response);
    if (rc == H2_PAL_ERR_WOULD_BLOCK) return GZC_ERR_WOULD_BLOCK;
    finished = pending->deferred;
    memset(pending, 0, sizeof(*pending));
  } else {
    rc = handler->invoke(
        handler->user, handler->tool,
        (h2_gizclaw_rpc_bytes_t){(const uint8_t*)request_payload.data,
                                 request_payload.len},
        &response);
  }
  if (rc == H2_PAL_OK && response.deferred.poll != NULL) {
    h2_gizclaw_rpc_deferred_response_t deferred = response.deferred;
    bool valid = finished.poll == NULL && channel != NULL &&
                 deferred.close != NULL && deferred.timeout_ms > 0u &&
                 deferred.timeout_ms <= 120000u && !response.has_error &&
                 response.payload.len == 0u && response.on_complete == NULL;
    uint64_t now = 0u;
    rc = valid ? h2_pal_time_get_monotonic_ms(client->config.time, &now)
               : H2_PAL_ERR_INVALID_ARG;
    pending = NULL;
    for (size_t i = 0u; i < GZC_RPC_MAX_INBOUND_CHANNELS; ++i)
      if (client->pending_providers[i].deferred.poll == NULL) {
        pending = &client->pending_providers[i];
        break;
      }
    if (rc == H2_PAL_OK && pending == NULL) rc = H2_PAL_ERR_BUSY;
    if (rc == H2_PAL_OK) {
      *pending = (h2_gizclaw_pending_provider_t){
          .channel = channel,
          .deferred = deferred,
          .deadline_ms = now > UINT64_MAX - deferred.timeout_ms
                             ? UINT64_MAX
                             : now + deferred.timeout_ms};
      return GZC_ERR_WOULD_BLOCK;
    }
    if (deferred.close != NULL) deferred.close(deferred.user, rc);
  }
  const int finished_result = rc;
  if (rc != H2_PAL_OK && finished.close != NULL) {
    response = (h2_gizclaw_rpc_provider_response_t){
        .has_error = true, .error_code = h2_gizclaw_mhs_error_internal(rc)};
    rc = H2_PAL_OK;
  }
  /* Only an admitted deferred reply may ask the SDK to retry this channel. */
  if (rc != H2_PAL_OK)
    return rc == H2_PAL_ERR_WOULD_BLOCK ? GZC_ERR_RPC
                                        : h2_gizclaw_provider_result_to_gzc(rc);
  const gzc_rpc_provider_response_t gzc_response = {
      .payload = response.payload.data,
      .payload_len = response.payload.len,
      .has_error = response.has_error,
      .error_code = response.error_code,
      .error_message = gzc_str_from_parts(
          (const char*)response.error_message.data, response.error_message.len),
  };
  h2_gizclaw_provider_completion_t* completion = NULL;
  const bool drain =
      h2_gizclaw_local_network_response_needs_drain_internal(&response);
  if (response.on_complete != NULL && drain) {
    for (size_t i = 0u; i < GZC_RPC_MAX_INBOUND_CHANNELS; ++i) {
      if (client->provider_completions[i].callback == NULL) {
        completion = &client->provider_completions[i];
        break;
      }
    }
    if (completion == NULL || channel == NULL || response.has_error) {
      if (finished.close != NULL)
        finished.close(finished.user, H2_PAL_ERR_INVALID_STATE);
      response.on_complete(response.complete_user, H2_PAL_ERR_INVALID_STATE);
      return GZC_ERR_RPC;
    }
    *completion =
        (h2_gizclaw_provider_completion_t){.channel = channel,
                                           .callback = response.on_complete,
                                           .user = response.complete_user};
    uint64_t now = 0u;
    const int clock_result =
        h2_pal_time_get_monotonic_ms(client->config.time, &now);
    if (clock_result != H2_PAL_OK) {
      memset(completion, 0, sizeof(*completion));
      if (finished.close != NULL) finished.close(finished.user, clock_result);
      response.on_complete(response.complete_user, clock_result);
      return h2_gizclaw_provider_result_to_gzc(clock_result);
    }
    const uint64_t budget = (uint64_t)(client->config.write_timeout_ms > 0
                                           ? client->config.write_timeout_ms
                                           : client->config.connect_timeout_ms);
    completion->deadline_ms =
        now > UINT64_MAX - budget ? UINT64_MAX : now + budget;
  }
  rc = respond(respond_userdata, &gzc_response);
  if (finished.close != NULL)
    finished.close(finished.user, finished_result != H2_PAL_OK
                                      ? finished_result
                                      : h2_gizclaw_result_from_gzc(rc));
  h2_gizclaw_local_network_response_copied_internal(&response);
  if (!drain && response.on_complete)
    response.on_complete(response.complete_user,
                         response.has_error ? H2_PAL_ERR_INVALID_STATE
                                            : h2_gizclaw_result_from_gzc(rc));
  if (completion != NULL && rc != GZC_OK) completion->failed = true;
  return rc;
}

static int h2_gizclaw_mhs_bridge(void* userdata, int method, gzc_str_t payload,
                                 gzc_rpc_provider_respond_fn respond,
                                 void* respond_userdata) {
  h2_gizclaw_client_t* client = userdata;
  h2_gizclaw_rpc_provider_response_t response = {0};
  uint8_t* storage = NULL;
  int rc =
      h2_gizclaw_is_canceled(client) ? H2_PAL_ERR_CLOSED
      : client->local_service
          ? h2_gizclaw_local_network_mhs_internal(
                client->local_service, method,
                (h2_gizclaw_rpc_bytes_t){(const uint8_t*)payload.data,
                                         payload.len},
                &response)
          : h2_gizclaw_mhs_request_internal(
                client->config.mhs_devices, client->config.mhs_device_count,
                method == H2_GIZCLAW_RPC_CLIENT_MHS_V0_WRITE,
                client->config.allocator,
                (h2_gizclaw_rpc_bytes_t){(const uint8_t*)payload.data,
                                         payload.len},
                &response, &storage);
  gzc_rpc_provider_response_t result = {
      .payload = response.payload.data,
      .payload_len = response.payload.len,
      .has_error = response.has_error,
      .error_code = response.error_code,
      .error_message = {(const char*)response.error_message.data,
                        response.error_message.len}};
  if (rc != H2_PAL_OK) {
    result.has_error = true;
    result.error_code = h2_gizclaw_mhs_error_internal(rc);
  }
  int result_rc = respond(respond_userdata, &result);
  h2_gizclaw_local_network_response_copied_internal(&response);
  if (response.on_complete)
    response.on_complete(response.complete_user,
                         h2_gizclaw_result_from_gzc(result_rc));
  h2_pal_mem_free(client->config.allocator, storage);
  return result_rc;
}

static bool h2_gizclaw_gzc_str_has_prefix_cstr(gzc_str_t value,
                                               const char* prefix) {
  size_t prefix_len = strlen(prefix);
  return value.data != NULL && value.len >= prefix_len &&
         memcmp(value.data, prefix, prefix_len) == 0;
}

static int h2_gizclaw_remote_service_index(h2_gizclaw_client_t* client,
                                           gzc_rtc_channel_t* channel) {
  if (client == NULL || channel == NULL) {
    return -1;
  }
  for (size_t i = 0u; i < GZC_RPC_MAX_INBOUND_CHANNELS; ++i) {
    if (client->remote_service_channels[i] == channel) {
      return (int)i;
    }
  }
  return -1;
}

static h2_gizclaw_local_channel_t* h2_gizclaw_local_channel_find(
    h2_gizclaw_client_t* client, gzc_rtc_channel_t* channel) {
  for (h2_gizclaw_local_channel_t* entry =
           h2_atomic_load(&client->local_channels);
       entry != NULL; entry = entry->next) {
    if (entry->channel == channel) return entry;
  }
  return NULL;
}

/* Other clients can inspect this registry while resolving an SDK handle.
 * Publish stable nodes; reuse their slots and retain storage until deinit. */
static int h2_gizclaw_reserve_local_channel(
    h2_gizclaw_client_t* client, h2_gizclaw_local_channel_t** out_entry) {
  h2_gizclaw_local_channel_t* entry =
      h2_gizclaw_local_channel_find(client, NULL);
  if (entry == NULL) {
    entry = h2_pal_mem_alloc(client->config.allocator, sizeof(*entry));
    if (entry == NULL) return GZC_ERR_NO_MEMORY;
    *entry = (h2_gizclaw_local_channel_t){0};
    if (h2_atomic_ptr_init(&entry->live_channel, NULL) != H2_ATOMIC_OK) {
      h2_pal_mem_free(client->config.allocator, entry);
      return GZC_ERR_NO_MEMORY;
    }
    entry->next = h2_atomic_load(&client->local_channels);
    h2_atomic_store(&client->local_channels, entry);
  }
  *out_entry = entry;
  return GZC_OK;
}

static void h2_gizclaw_unmark_local_channel(h2_gizclaw_client_t* client,
                                            gzc_rtc_channel_t* channel) {
  if (client == NULL || channel == NULL) return;
  h2_gizclaw_local_channel_t* entry =
      h2_gizclaw_local_channel_find(client, channel);
  if (entry != NULL) {
    h2_atomic_store(&entry->live_channel, NULL);
    entry->channel = NULL;
    entry->write_blocked = false;
    entry->close_requested = false;
  }
}

static bool h2_gizclaw_mark_remote_service(h2_gizclaw_client_t* client,
                                           gzc_rtc_channel_t* channel) {
  if (client == NULL || channel == NULL) {
    return false;
  }
  if (h2_gizclaw_remote_service_index(client, channel) >= 0) {
    return false;
  }
  for (size_t i = 0u; i < GZC_RPC_MAX_INBOUND_CHANNELS; ++i) {
    if (client->remote_service_channels[i] == NULL) {
      client->remote_service_channels[i] = channel;
      return true;
    }
  }
  return false;
}

static void h2_gizclaw_unmark_remote_service(h2_gizclaw_client_t* client,
                                             gzc_rtc_channel_t* channel) {
  int index = h2_gizclaw_remote_service_index(client, channel);
  if (index >= 0) {
    client->remote_service_channels[index] = NULL;
    client->remote_channel_write_blocked[index] = false;
  }
}

static bool* h2_gizclaw_channel_write_blocked(h2_gizclaw_client_t* client,
                                              gzc_rtc_channel_t* channel) {
  h2_gizclaw_local_channel_t* entry =
      h2_gizclaw_local_channel_find(client, channel);
  if (entry != NULL) return &entry->write_blocked;
  int index = h2_gizclaw_remote_service_index(client, channel);
  return index >= 0 ? &client->remote_channel_write_blocked[index] : NULL;
}

static void h2_gzc_writable(h2_gizclaw_client_t* client,
                            h2_pal_webrtc_peer_t* peer) {
  if (client == NULL) return;
  for (h2_gizclaw_local_channel_t* entry =
           h2_atomic_load(&client->local_channels);
       entry != NULL; entry = entry->next) {
    gzc_rtc_channel_t* channel = entry->channel;
    if (channel == NULL || entry->close_requested || !entry->write_blocked)
      continue;
    entry->write_blocked = false;
    if (client->gzc_callbacks.on_channel_buffered_amount_low != NULL)
      client->gzc_callbacks.on_channel_buffered_amount_low(
          client->gzc_callbacks.userdata, (gzc_rtc_peer_t*)peer, channel);
  }
  for (size_t i = 0u; i < GZC_RPC_MAX_INBOUND_CHANNELS; ++i) {
    gzc_rtc_channel_t* channel = client->remote_service_channels[i];
    if (channel == NULL || !client->remote_channel_write_blocked[i]) continue;
    client->remote_channel_write_blocked[i] = false;
    if (client->gzc_callbacks.on_channel_buffered_amount_low != NULL)
      client->gzc_callbacks.on_channel_buffered_amount_low(
          client->gzc_callbacks.userdata, (gzc_rtc_peer_t*)peer, channel);
  }
}

static bool h2_gizclaw_channel_is_live(h2_gizclaw_client_t* client,
                                       gzc_rtc_channel_t* channel) {
  if (client == NULL || channel == NULL) return false;
  for (h2_gizclaw_local_channel_t* entry =
           h2_atomic_load(&client->local_channels);
       entry != NULL; entry = entry->next) {
    if (h2_atomic_load(&entry->live_channel) == channel) return true;
  }
  return h2_gizclaw_remote_service_index(client, channel) >= 0;
}

static h2_gizclaw_client_t* h2_gizclaw_client_for_channel(
    gzc_rtc_channel_t* channel) {
  for (h2_gizclaw_client_t* client = s_clients; client != NULL;
       client = client->next_client) {
    if (h2_gizclaw_channel_is_live(client, channel)) {
      return client;
    }
  }
#if defined(H2_GIZCLAW_TESTING)
  return s_test_webrtc_client;
#else
  return NULL;
#endif
}

static void h2_gizclaw_reset_local_channel_state(h2_gizclaw_client_t* client) {
  if (client != NULL) {
    memset(&client->local_channel_state, 0,
           sizeof(client->local_channel_state));
  }
}

static bool h2_gizclaw_local_channel_create_matches(
    const h2_gizclaw_local_channel_state_t* pending,
    const h2_pal_webrtc_channel_info_t* info) {
  return pending != NULL && pending->create_in_progress && info != NULL &&
         pending->create_label.data != NULL && info->label.data != NULL &&
         info->label.len == pending->create_label.len &&
         memcmp(info->label.data, pending->create_label.data,
                info->label.len) == 0 &&
         (info->ordered != 0) == pending->create_ordered &&
         (info->reliable != 0) == pending->create_reliable;
}

static bool h2_gizclaw_retain_local_channel_state(
    h2_gizclaw_local_channel_state_t* pending, h2_pal_webrtc_peer_t* peer,
    h2_pal_webrtc_channel_t* channel, const h2_pal_webrtc_channel_info_t* info,
    h2_pal_webrtc_channel_state_t state) {
  if (pending == NULL || peer == NULL || channel == NULL ||
      (pending->ready && pending->channel != channel) ||
      (info != NULL && (info->label.data == NULL ||
                        info->label.len >= sizeof(pending->label)))) {
    return false;
  }
  if (pending->ready &&
      (pending->state == H2_PAL_WEBRTC_CHANNEL_CLOSED ||
       pending->state == H2_PAL_WEBRTC_CHANNEL_ERROR) &&
      state == H2_PAL_WEBRTC_CHANNEL_OPEN) {
    return true;
  }
  pending->ready = true;
  pending->peer = peer;
  pending->channel = channel;
  pending->state = state;
  pending->has_info = info != NULL;
  memset(&pending->info, 0, sizeof(pending->info));
  if (info != NULL) {
    memcpy(pending->label, info->label.data, info->label.len);
    pending->label[info->label.len] = '\0';
    pending->info = *info;
    pending->info.label.data = pending->label;
  }
  return true;
}

static void h2_gizclaw_log_error(h2_gizclaw_client_t* client, const char* stage,
                                 int rc) {
  if (client == NULL || client->config.log == NULL) {
    return;
  }
  char message[96];
  (void)snprintf(message, sizeof(message), "stage=%s gzc_rc=%d", stage, rc);
  (void)h2_pal_log_write(client->config.log, H2_PAL_LOG_ERROR, "gizclaw",
                         message);
}

static void h2_gizclaw_log_webrtc_rc(h2_gizclaw_client_t* client,
                                     const char* stage, int rc) {
  if (client == NULL || client->config.log == NULL) {
    return;
  }
  char message[96];
  (void)snprintf(message, sizeof(message), "webrtc_stage=%s rc=%d", stage, rc);
  (void)h2_pal_log_write(client->config.log,
                         rc == H2_PAL_OK ? H2_PAL_LOG_INFO : H2_PAL_LOG_ERROR,
                         "gizclaw", message);
}

static void h2_gizclaw_log_infof(h2_gizclaw_client_t* client, const char* fmt,
                                 int a, int b, size_t c) {
  if (client == NULL || client->config.log == NULL) {
    return;
  }
  char message[128];
  (void)snprintf(message, sizeof(message), fmt, a, b, c);
  (void)h2_pal_log_write(client->config.log, H2_PAL_LOG_INFO, "gizclaw",
                         message);
}

/* Only a validated authority and the fixed server-info path are retained.
 * Arbitrary paths, userinfo, query and fragments may contain credentials. */
static void h2_gizclaw_log_http_result(h2_gizclaw_client_t* client,
                                       const gzc_http_request_t* request,
                                       const h2_pal_http_response_t* response,
                                       int rc, uint64_t start_ms,
                                       bool clock_valid) {
  if (client->config.log == NULL) return;
  char endpoint[96] = "redacted";
  const char* scheme = "unknown";
  const char* path = "redacted";
  const char* url = request->url.data;
  size_t len = request->url.len;
  size_t begin = 0u;
  if (url != NULL) {
    if (len >= 7u && memcmp(url, "http://", 7u) == 0) {
      begin = 7u;
      scheme = "http";
    } else if (len >= 8u && memcmp(url, "https://", 8u) == 0) {
      begin = 8u;
      scheme = "https";
    }
    size_t end = begin;
    while (end < len && url[end] != '/' && url[end] != '?' && url[end] != '#')
      ++end;
    size_t path_end = end;
    while (path_end < len && url[path_end] != '?' && url[path_end] != '#')
      ++path_end;
    if (path_end - end == sizeof("/server-info") - 1u &&
        memcmp(url + end, "/server-info", sizeof("/server-info") - 1u) == 0) {
      path = "/server-info";
    }
    for (size_t i = begin; i < end; ++i) {
      if (url[i] == '@') begin = i + 1u;
    }
    bool safe = end > begin && end - begin < sizeof(endpoint);
    for (size_t i = begin; i < end; ++i) {
      unsigned char c = (unsigned char)url[i];
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '-' || c == ':' ||
            c == '[' || c == ']'))
        safe = false;
    }
    if (safe) {
      memcpy(endpoint, url + begin, end - begin);
      endpoint[end - begin] = '\0';
    }
  }
  uint64_t end_ms = 0u;
  clock_valid =
      clock_valid &&
      h2_pal_time_get_monotonic_ms(client->config.time, &end_ms) == H2_PAL_OK &&
      end_ms >= start_ms;
  const char* method = "UNKNOWN";
  switch ((h2_pal_http_method_t)request->method) {
    case H2_PAL_HTTP_GET:
      method = "GET";
      break;
    case H2_PAL_HTTP_POST:
      method = "POST";
      break;
    case H2_PAL_HTTP_PUT:
      method = "PUT";
      break;
    case H2_PAL_HTTP_PATCH:
      method = "PATCH";
      break;
    case H2_PAL_HTTP_DELETE:
      method = "DELETE";
      break;
    case H2_PAL_HTTP_HEAD:
      method = "HEAD";
      break;
    case H2_PAL_HTTP_OPTIONS:
      method = "OPTIONS";
      break;
    default:
      break;
  }
  char message[320];
  (void)snprintf(
      message, sizeof(message),
      "http_result method=%s scheme=%s endpoint=%s path=%s pal_rc=%d status=%d "
      "body_len=%zu elapsed_ms=%llu clock_valid=%d",
      method, scheme, endpoint, path, rc, response->status_code,
      response->body_len,
      (unsigned long long)(clock_valid ? end_ms - start_ms : 0u),
      (int)clock_valid);
  bool failed = rc != H2_PAL_OK || response->status_code < 200 ||
                response->status_code >= 300;
  (void)h2_pal_log_write(client->config.log,
                         failed ? H2_PAL_LOG_ERROR : H2_PAL_LOG_INFO, "gizclaw",
                         message);
}

static void h2_gizclaw_log_rpc_error(h2_gizclaw_client_t* client,
                                     h2_gizclaw_rpc_method_t method,
                                     int error_code, const char* error_message,
                                     size_t error_message_len) {
  if (client == NULL || client->config.log == NULL) {
    return;
  }
  char message[256];
  const int text_len = error_message_len > 160u ? 160 : (int)error_message_len;
  (void)snprintf(message, sizeof(message),
                 "rpc_error method=%d code=%d message=%.*s", (int)method,
                 error_code, text_len,
                 error_message != NULL ? error_message : "");
  (void)h2_pal_log_write(client->config.log, H2_PAL_LOG_ERROR, "gizclaw",
                         message);
}

void h2_gizclaw_client_log_rpc_error_internal(h2_gizclaw_client_t* client,
                                              h2_gizclaw_rpc_method_t method,
                                              int error_code,
                                              const char* error_message,
                                              size_t error_message_len) {
  h2_gizclaw_log_rpc_error(client, method, error_code, error_message,
                           error_message_len);
}

static void* h2_gzc_malloc(void* user, size_t size) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  return h2_pal_mem_alloc(client->config.allocator, size);
}

static void* h2_gzc_realloc(void* user, void* ptr, size_t size) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  return h2_pal_mem_realloc(client->config.allocator, ptr, size);
}

static void h2_gzc_free(void* user, void* ptr) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  h2_pal_mem_free(client->config.allocator, ptr);
}

static int64_t h2_gzc_time_instant_ms(void* user) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  const h2_pal_time_api_t* api = client->config.time;
  uint64_t monotonic_ms = 0;
  if (api == NULL ||
      h2_pal_time_get_monotonic_ms(api, &monotonic_ms) != H2_PAL_OK) {
    return 0;
  }
  return (int64_t)monotonic_ms;
}

static int64_t h2_gzc_time_unix_ms(void* user) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  const h2_pal_time_api_t* api = client->config.time;
  uint64_t wall_ms = 0;
  if (api == NULL || h2_pal_time_get_wall_ms(api, &wall_ms) != H2_PAL_OK) {
    return 0;
  }
  return (int64_t)wall_ms;
}

static int h2_gzc_random(void* user, uint8_t* out, size_t len) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  if (client->config.crypto == NULL) {
    return GZC_ERR_UNSUPPORTED;
  }
  int rc = h2_pal_crypto_random(client->config.crypto, out, len);
  if (rc != H2_PAL_OK) {
    h2_gizclaw_log_error(client, "random", rc);
  }
  return rc == H2_PAL_OK ? GZC_OK
                         : (rc == H2_PAL_ERR_UNSUPPORTED ? GZC_ERR_UNSUPPORTED
                                                         : GZC_ERR_SIGNALING);
}

static void h2_gzc_log(void* user, gzc_log_level_t level, gzc_str_t message) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  if (client->config.log == NULL || message.data == NULL) {
    return;
  }
  h2_pal_log_level_t h2_level = H2_PAL_LOG_INFO;
  if (level == GZC_LOG_DEBUG) {
    h2_level = H2_PAL_LOG_DEBUG;
  } else if (level == GZC_LOG_WARN) {
    h2_level = H2_PAL_LOG_WARN;
  } else if (level == GZC_LOG_ERROR) {
    h2_level = H2_PAL_LOG_ERROR;
  }
  char stack_buf[160];
  const char* text = message.data;
  if (message.len >= sizeof(stack_buf)) {
    memcpy(stack_buf, message.data, sizeof(stack_buf) - 1u);
    stack_buf[sizeof(stack_buf) - 1u] = '\0';
    text = stack_buf;
  }
  (void)h2_pal_log_write(client->config.log, h2_level, "gizclaw", text);
}

static int h2_gzc_keypair_from_private(void* user, const gzc_key_t* private_key,
                                       gzc_keypair_t* out_keypair) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  if (client->config.crypto == NULL || private_key == NULL ||
      out_keypair == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  h2_pal_x25519_private_key_t h2_private;
  h2_pal_x25519_public_key_t h2_public;
  memcpy(h2_private.bytes, private_key->bytes, sizeof(h2_private.bytes));
  int rc = h2_pal_crypto_x25519_public_key_from_private(
      client->config.crypto, &h2_private, &h2_public);
  if (rc != H2_PAL_OK) {
    h2_gizclaw_log_error(client, "keypair_from_private", rc);
    return rc == H2_PAL_ERR_UNSUPPORTED ? GZC_ERR_UNSUPPORTED
                                        : GZC_ERR_SIGNALING;
  }
  memcpy(out_keypair->private_key.bytes, private_key->bytes,
         sizeof(out_keypair->private_key.bytes));
  memcpy(out_keypair->public_key.bytes, h2_public.bytes,
         sizeof(out_keypair->public_key.bytes));
  return GZC_OK;
}

static int h2_gzc_dh(void* user, const gzc_keypair_t* local,
                     const gzc_public_key_t* remote, gzc_key_t* out_shared) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  if (client->config.crypto == NULL || local == NULL || remote == NULL ||
      out_shared == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  h2_pal_x25519_private_key_t h2_private;
  h2_pal_x25519_public_key_t h2_remote;
  h2_pal_x25519_shared_secret_t h2_shared;
  memcpy(h2_private.bytes, local->private_key.bytes, sizeof(h2_private.bytes));
  memcpy(h2_remote.bytes, remote->bytes, sizeof(h2_remote.bytes));
  int rc = h2_pal_crypto_x25519_shared_secret(
      client->config.crypto, &h2_private, &h2_remote, &h2_shared);
  if (rc != H2_PAL_OK) {
    h2_gizclaw_log_error(client, "dh", rc);
    return rc == H2_PAL_ERR_UNSUPPORTED ? GZC_ERR_UNSUPPORTED
                                        : GZC_ERR_SIGNALING;
  }
  memcpy(out_shared->bytes, h2_shared.bytes, sizeof(out_shared->bytes));
  return GZC_OK;
}

static int h2_gzc_hkdf_sha256(void* user, const uint8_t* secret,
                              size_t secret_len, const uint8_t* salt,
                              size_t salt_len, gzc_str_t info, uint8_t* out,
                              size_t out_len) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  if (client->config.crypto == NULL) {
    return GZC_ERR_UNSUPPORTED;
  }
  int rc = h2_pal_crypto_hkdf_sha256(client->config.crypto, secret, secret_len,
                                     salt, salt_len, (const uint8_t*)info.data,
                                     info.len, out, out_len);
  if (rc != H2_PAL_OK) {
    h2_gizclaw_log_error(client, "hkdf_sha256", rc);
  }
  return rc == H2_PAL_OK ? GZC_OK
                         : (rc == H2_PAL_ERR_UNSUPPORTED ? GZC_ERR_UNSUPPORTED
                                                         : GZC_ERR_SIGNALING);
}

static int h2_gzc_aead(h2_gizclaw_client_t* client, bool seal,
                       gzc_cipher_mode_t mode, const uint8_t* key,
                       size_t key_len, const uint8_t* nonce, size_t nonce_len,
                       const uint8_t* input, size_t input_len,
                       const uint8_t* aad, size_t aad_len, gzc_buf_t* out) {
  if (client == NULL || client->config.crypto == NULL || out == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  if (mode != GZC_CIPHER_PLAINTEXT && mode != GZC_CIPHER_CHACHA20_POLY1305 &&
      mode != GZC_CIPHER_AES_256_GCM) {
    return GZC_ERR_UNSUPPORTED;
  }
  size_t needed = input_len;
  if (seal && mode != GZC_CIPHER_PLAINTEXT) {
    if (input_len > ((size_t)-1) - 16u) {
      return GZC_ERR_NO_MEMORY;
    }
    needed = input_len + 16u;
  } else if (!seal && mode != GZC_CIPHER_PLAINTEXT) {
    if (input_len < 16u) {
      return GZC_ERR_INVALID_ARGUMENT;
    }
    needed = input_len - 16u;
  }
  int reserve_rc = gzc_buf_reserve(out, &client->platform, needed);
  if (reserve_rc != GZC_OK) {
    return reserve_rc;
  }
  if (mode == GZC_CIPHER_PLAINTEXT) {
    if (needed != 0u && (input == NULL || out->data == NULL)) {
      return GZC_ERR_INVALID_ARGUMENT;
    }
    if (needed != 0u) {
      memmove(out->data, input, needed);
    }
    out->len = needed;
    return GZC_OK;
  }
  h2_pal_crypto_aead_algorithm_t algorithm =
      mode == GZC_CIPHER_CHACHA20_POLY1305
          ? H2_PAL_CRYPTO_AEAD_CHACHA20_POLY1305
          : H2_PAL_CRYPTO_AEAD_AES_256_GCM;
  h2_pal_crypto_buf_t h2_out = {
      .data = out->data,
      .len = out->len,
      .cap = out->cap,
  };
  int rc;
  if (seal) {
    rc = h2_pal_crypto_aead_seal(client->config.crypto, algorithm, key, key_len,
                                 nonce, nonce_len, input, input_len, aad,
                                 aad_len, &h2_out);
  } else {
    rc = h2_pal_crypto_aead_open(client->config.crypto, algorithm, key, key_len,
                                 nonce, nonce_len, input, input_len, aad,
                                 aad_len, &h2_out);
  }
  if (rc != H2_PAL_OK) {
    h2_gizclaw_log_error(client, seal ? "aead_seal" : "aead_open", rc);
    return rc == H2_PAL_ERR_UNSUPPORTED ? GZC_ERR_UNSUPPORTED
                                        : GZC_ERR_SIGNALING;
  }
  out->data = h2_out.data;
  out->len = h2_out.len;
  out->cap = h2_out.cap;
  return GZC_OK;
}

static int h2_gzc_aead_seal(void* user, gzc_cipher_mode_t mode,
                            const uint8_t* key, size_t key_len,
                            const uint8_t* nonce, size_t nonce_len,
                            const uint8_t* plaintext, size_t plaintext_len,
                            const uint8_t* aad, size_t aad_len,
                            gzc_buf_t* out_ciphertext) {
  return h2_gzc_aead((h2_gizclaw_client_t*)user, true, mode, key, key_len,
                     nonce, nonce_len, plaintext, plaintext_len, aad, aad_len,
                     out_ciphertext);
}

static int h2_gzc_aead_open(void* user, gzc_cipher_mode_t mode,
                            const uint8_t* key, size_t key_len,
                            const uint8_t* nonce, size_t nonce_len,
                            const uint8_t* ciphertext, size_t ciphertext_len,
                            const uint8_t* aad, size_t aad_len,
                            gzc_buf_t* out_plaintext) {
  return h2_gzc_aead((h2_gizclaw_client_t*)user, false, mode, key, key_len,
                     nonce, nonce_len, ciphertext, ciphertext_len, aad, aad_len,
                     out_plaintext);
}

static int h2_gzc_http_request(void* user, const gzc_http_request_t* request,
                               gzc_http_response_t* out_response) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  if (client == NULL || client->config.http == NULL || request == NULL ||
      out_response == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  h2_pal_http_header_t stack_headers[8];
  h2_pal_http_header_t* headers = stack_headers;
  if (request->header_count >
      (sizeof(stack_headers) / sizeof(stack_headers[0]))) {
    headers = (h2_pal_http_header_t*)h2_pal_mem_alloc(
        client->config.allocator, request->header_count * sizeof(headers[0]));
    if (headers == NULL) {
      return GZC_ERR_NO_MEMORY;
    }
  }
  for (size_t i = 0u; i < request->header_count; ++i) {
    headers[i].name.data = request->headers[i].name.data;
    headers[i].name.len = request->headers[i].name.len;
    headers[i].value.data = request->headers[i].value.data;
    headers[i].value.len = request->headers[i].value.len;
  }

  h2_pal_http_request_t h2_request = {
      .method = (h2_pal_http_method_t)request->method,
      .url = {.data = request->url.data, .len = request->url.len},
      .headers = headers,
      .header_count = request->header_count,
      .body = request->body,
      .body_len = request->body_len,
      /* Cancellation is orthogonal to the caller's service deadline. */
      .timeout_ms = request->timeout_ms,
      .retry_count = request->retry_count,
      .response_allocator = client->config.allocator,
      .allocator = client->config.allocator,
      .cancel_cb = h2_gzc_http_canceled,
      .cancel_user = client,
  };
  h2_pal_http_response_t h2_response;
  h2_pal_http_response_reset(&h2_response);
  uint64_t start_ms = 0u;
  bool clock_valid =
      h2_pal_time_get_monotonic_ms(client->config.time, &start_ms) == H2_PAL_OK;
  int rc = h2_pal_http_request(client->config.http, &h2_request, &h2_response);
  if (headers != stack_headers) {
    h2_pal_mem_free(client->config.allocator, headers);
  }
  h2_gizclaw_log_http_result(client, request, &h2_response, rc, start_ms,
                             clock_valid);
  if (rc != H2_PAL_OK) {
    h2_pal_http_response_free(client->config.http, &h2_response);
    return GZC_ERR_HTTP;
  }
  out_response->status_code = h2_response.status_code;
  out_response->content_length = h2_response.content_length;
  out_response->body.data = h2_response.body;
  out_response->body.len = h2_response.body_len;
  out_response->body.cap = h2_response.body_len;
  return GZC_OK;
}

#if defined(H2_GIZCLAW_TESTING)
int h2_gizclaw_test_http_request(h2_gizclaw_client_t* client,
                                 const gzc_http_request_t* request,
                                 gzc_http_response_t* response) {
  return h2_gzc_http_request(client, request, response);
}
#endif

static void h2_gzc_http_response_free(void* user,
                                      gzc_http_response_t* response) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  if (client == NULL || response == NULL) {
    return;
  }
  h2_pal_http_response_t h2_response = {
      .status_code = response->status_code,
      .content_length = response->content_length,
      .body = response->body.data,
      .body_len = response->body.len,
      .allocator = client->config.allocator,
  };
  h2_pal_http_response_free(client->config.http, &h2_response);
  response->body.data = NULL;
  response->body.len = 0;
  response->body.cap = 0;
}

static void h2_gzc_peer_state(void* user, h2_pal_webrtc_peer_t* peer,
                              h2_pal_webrtc_peer_state_t state) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  h2_gizclaw_log_infof(client, "webrtc_peer_state=%d", (int)state, 0, 0u);
  if (client != NULL && client->gzc_callbacks.on_peer_state != NULL) {
    client->gzc_callbacks.on_peer_state(client->gzc_callbacks.userdata,
                                        (gzc_rtc_peer_t*)peer,
                                        (gzc_rtc_peer_state_t)state);
  }
}

static void h2_gzc_local_sdp(void* user, h2_pal_webrtc_peer_t* peer,
                             h2_pal_webrtc_sdp_type_t type,
                             h2_pal_webrtc_str_t sdp) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  if (client != NULL && client->gzc_callbacks.on_local_sdp != NULL) {
    client->gzc_callbacks.on_local_sdp(
        client->gzc_callbacks.userdata, (gzc_rtc_peer_t*)peer,
        (gzc_rtc_sdp_type_t)type, gzc_str_from_parts(sdp.data, sdp.len));
  }
}

static void h2_gizclaw_dispatch_channel_state(
    h2_gizclaw_client_t* client, h2_pal_webrtc_peer_t* peer,
    h2_pal_webrtc_channel_t* channel, const h2_pal_webrtc_channel_info_t* info,
    h2_pal_webrtc_channel_state_t state) {
  if (client != NULL && (state == H2_PAL_WEBRTC_CHANNEL_CLOSED ||
                         state == H2_PAL_WEBRTC_CHANNEL_ERROR)) {
    close_pending_providers(client, (gzc_rtc_channel_t*)channel,
                            H2_PAL_ERR_CLOSED);
    h2_gizclaw_provider_completion_t* completion =
        provider_completion_for_channel(client, (gzc_rtc_channel_t*)channel);
    if (completion != NULL) {
      completion->peer_closed = state == H2_PAL_WEBRTC_CHANNEL_CLOSED;
      /* A terminal PAL event retires the handle; its pointer is now identity
       * only and must not be closed after the event lease is released. */
      if (state == H2_PAL_WEBRTC_CHANNEL_ERROR || !completion->response_sent)
        completion->failed = true;
    }
  }
  if (client != NULL && client->gzc_callbacks.on_channel_state != NULL) {
    gzc_rtc_channel_info_t gzc_info;
    memset(&gzc_info, 0, sizeof(gzc_info));
    if (info != NULL) {
      gzc_info.label = gzc_str_from_parts(info->label.data, info->label.len);
      gzc_info.stream_id = info->stream_id;
      gzc_info.ordered = info->ordered != 0;
      gzc_info.reliable = info->reliable != 0;
    }
    if (state == H2_PAL_WEBRTC_CHANNEL_OPEN && info != NULL &&
        h2_gizclaw_gzc_str_has_prefix_cstr(gzc_info.label,
                                           "giznet/v1/service/") &&
        gzc_info.ordered && gzc_info.reliable &&
        h2_gizclaw_local_channel_find(client, (gzc_rtc_channel_t*)channel) ==
            NULL &&
        h2_gizclaw_mark_remote_service(client, (gzc_rtc_channel_t*)channel) &&
        client->gzc_callbacks.on_remote_channel != NULL) {
      client->gzc_callbacks.on_remote_channel(
          client->gzc_callbacks.userdata, (gzc_rtc_peer_t*)peer,
          (gzc_rtc_channel_t*)channel, &gzc_info);
    } else if (state == H2_PAL_WEBRTC_CHANNEL_CLOSED ||
               state == H2_PAL_WEBRTC_CHANNEL_ERROR) {
      h2_gizclaw_unmark_remote_service(client, (gzc_rtc_channel_t*)channel);
      h2_gizclaw_unmark_local_channel(client, (gzc_rtc_channel_t*)channel);
    }
    client->gzc_callbacks.on_channel_state(
        client->gzc_callbacks.userdata, (gzc_rtc_peer_t*)peer,
        (gzc_rtc_channel_t*)channel, info == NULL ? NULL : &gzc_info,
        (gzc_rtc_channel_state_t)state);
  }
}

static void h2_gzc_channel_state(void* user, h2_pal_webrtc_peer_t* peer,
                                 h2_pal_webrtc_channel_t* channel,
                                 const h2_pal_webrtc_channel_info_t* info,
                                 h2_pal_webrtc_channel_state_t state) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  if (client == NULL) {
    return;
  }
  h2_gizclaw_local_channel_t* local =
      h2_gizclaw_local_channel_find(client, (gzc_rtc_channel_t*)channel);
  if (state == H2_PAL_WEBRTC_CHANNEL_OPEN && local != NULL &&
      local->close_requested) {
    /* An owned OPEN may already be queued when close consumes the alias. */
    return;
  }
  if (state == H2_PAL_WEBRTC_CHANNEL_CLOSED ||
      state == H2_PAL_WEBRTC_CHANNEL_ERROR) {
    /* PAL terminal callbacks revoke the opaque channel alias immediately.
     * GZC can issue a final close/send while dispatching a retained terminal
     * state; those adapter calls must not re-enter PAL with the stale alias. */
    h2_gizclaw_unmark_remote_service(client, (gzc_rtc_channel_t*)channel);
    h2_gizclaw_unmark_local_channel(client, (gzc_rtc_channel_t*)channel);
  }
  h2_gizclaw_local_channel_state_t* pending = &client->local_channel_state;
  if ((h2_gizclaw_local_channel_create_matches(pending, info) ||
       (pending->ready && pending->channel == channel)) &&
      h2_gizclaw_retain_local_channel_state(pending, peer, channel, info,
                                            state)) {
    return;
  }
  h2_gizclaw_dispatch_channel_state(client, peer, channel, info, state);
}

static void h2_gizclaw_dispatch_retained_local_channel_state(
    h2_gizclaw_client_t* client, h2_pal_webrtc_peer_t* peer) {
  if (client == NULL || !client->local_channel_state.ready ||
      client->local_channel_state.create_in_progress ||
      client->local_channel_state.peer != peer) {
    return;
  }
  h2_gizclaw_local_channel_state_t pending = client->local_channel_state;
  h2_gizclaw_reset_local_channel_state(client);
  if (pending.has_info) {
    pending.info.label.data = pending.label;
  }
  h2_gizclaw_dispatch_channel_state(client, pending.peer, pending.channel,
                                    pending.has_info ? &pending.info : NULL,
                                    pending.state);
}

static void h2_gzc_channel_message(void* user, h2_pal_webrtc_peer_t* peer,
                                   h2_pal_webrtc_channel_t* channel,
                                   const h2_pal_webrtc_channel_info_t* info,
                                   const uint8_t* data, size_t len,
                                   int is_text) {
  (void)info;
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  if (client != NULL && client->gzc_callbacks.on_channel_message != NULL) {
    gzc_rtc_channel_t* previous = client->provider_channel;
    client->provider_channel = (gzc_rtc_channel_t*)channel;
    client->gzc_callbacks.on_channel_message(
        client->gzc_callbacks.userdata, (gzc_rtc_peer_t*)peer,
        (gzc_rtc_channel_t*)channel, NULL, data, len, is_text != 0);
    client->provider_channel = previous;
  }
}

static void h2_gzc_opus_frame(void* user, h2_pal_webrtc_peer_t* peer,
                              const uint8_t* opus, size_t opus_len) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  if (client == NULL || client->opus_frame_callback == NULL ||
      client->opus_frame_peer != (gzc_rtc_peer_t*)peer) {
    return;
  }
  client->opus_frame_callback(client->opus_frame_callback_user,
                              (gzc_rtc_peer_t*)peer, opus, opus_len);
}

static int h2_gzc_peer_create(void* user,
                              const gzc_webrtc_callbacks_t* callbacks,
                              gzc_rtc_peer_t** out_peer) {
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)user;
  if (client == NULL || client->config.webrtc == NULL || callbacks == NULL ||
      out_peer == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  client->gzc_callbacks = *callbacks;
  h2_pal_webrtc_peer_t* peer = NULL;
  const h2_pal_webrtc_peer_config_t config = {
      .allocator = client->config.allocator,
  };
  int rc = h2_pal_webrtc_peer_create_with_config(client->config.webrtc, &config,
                                                 &peer);
  if (rc == H2_PAL_ERR_UNSUPPORTED && config.allocator != NULL) {
    /* The provider cannot place peer state in the client allocator; keep
     * the connection working on its default allocator and say so. */
    h2_gizclaw_log_webrtc_rc(client, "peer_allocator_unsupported", rc);
    rc = h2_pal_webrtc_peer_create(client->config.webrtc, &peer);
  }
  h2_gizclaw_log_webrtc_rc(client, "peer_create", rc);
  if (rc != H2_PAL_OK) {
    return GZC_ERR_WEBRTC;
  }
  if (client->config.webrtc_media_track != NULL) {
    rc = h2_pal_webrtc_peer_set_track(client->config.webrtc, peer,
                                      client->config.webrtc_media_track);
    h2_gizclaw_log_webrtc_rc(client, "peer_set_track", rc);
    if (rc != H2_PAL_OK) {
      h2_pal_webrtc_peer_close(client->config.webrtc, peer);
      return GZC_ERR_WEBRTC;
    }
  }
  client->webrtc_peer = peer;
  *out_peer = (gzc_rtc_peer_t*)peer;
  return GZC_OK;
}

#if defined(H2_GIZCLAW_TESTING)
void h2_gizclaw_test_set_event_ops(h2_gizclaw_test_event_send_fn send,
                                   h2_gizclaw_test_event_read_fn read,
                                   h2_gizclaw_test_event_close_fn close,
                                   void* user) {
  s_test_event_send = send;
  s_test_event_read = read;
  s_test_event_close = close;
  s_test_event_user = user;
}

void h2_gizclaw_test_set_packet_read(h2_gizclaw_test_packet_read_fn read,
                                     void* user) {
  s_test_packet_read = read;
  s_test_packet_read_user = user;
}

void h2_gizclaw_test_set_client_poll(h2_gizclaw_test_client_poll_fn poll,
                                     void* user) {
  s_test_client_poll = poll;
  s_test_client_poll_user = user;
}

gzc_event_stream_t* h2_gizclaw_test_replace_event_stream(
    h2_gizclaw_client_t* client, gzc_event_stream_t* events) {
  if (client == NULL) {
    return NULL;
  }
  gzc_event_stream_t* previous = client->events;
  client->events = events;
  return previous;
}

bool h2_gizclaw_test_client_terminal_closed(const h2_gizclaw_client_t* client) {
  return client != NULL && client->terminal_closed;
}

int gzc_client_try_write_bytes_internal(gzc_client_t* client,
                                        gzc_rtc_channel_t* channel,
                                        const uint8_t* data, size_t len,
                                        size_t* offset, bool* blocked,
                                        size_t max_chunks);
#endif

static int h2_gzc_peer_start_offer_active(gzc_rtc_peer_t* peer) {
  h2_gizclaw_client_t* client = h2_gizclaw_client_for_peer(peer);
  if (client == NULL || client->config.webrtc == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  int rc = h2_pal_webrtc_peer_start_offer(client->config.webrtc,
                                          (h2_pal_webrtc_peer_t*)peer);
  h2_gizclaw_log_webrtc_rc(client, "peer_start_offer", rc);
  return rc == H2_PAL_OK ? GZC_OK : GZC_ERR_WEBRTC;
}

static int h2_gzc_media_result(int rc) {
  switch (rc) {
    case H2_PAL_OK:
      return GZC_OK;
    case H2_PAL_ERR_INVALID_ARG:
      return GZC_ERR_INVALID_ARGUMENT;
    case H2_PAL_ERR_UNSUPPORTED:
      return GZC_ERR_UNSUPPORTED;
    case H2_PAL_ERR_CLOSED:
      return GZC_ERR_CLOSED;
    case H2_PAL_ERR_TIMEOUT:
      return GZC_ERR_TIMEOUT;
    case H2_PAL_ERR_WOULD_BLOCK:
      return GZC_ERR_WOULD_BLOCK;
    default:
      return GZC_ERR_WEBRTC;
  }
}

static int h2_gzc_peer_set_opus_frame_callback(gzc_rtc_peer_t* peer,
                                               gzc_rtc_opus_frame_cb callback,
                                               void* callback_user) {
  h2_gizclaw_client_t* client = h2_gizclaw_client_for_peer(peer);
  if (client == NULL || client->config.webrtc == NULL || peer == NULL ||
      (callback == NULL && callback_user != NULL)) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  client->opus_frame_peer = callback == NULL ? NULL : peer;
  client->opus_frame_callback = callback;
  client->opus_frame_callback_user = callback == NULL ? NULL : callback_user;
  return GZC_OK;
}

static int h2_gzc_peer_send_opus(gzc_rtc_peer_t* peer, const uint8_t* opus,
                                 size_t opus_len) {
  h2_gizclaw_client_t* client = h2_gizclaw_client_for_peer(peer);
  if (client == NULL || client->config.webrtc == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  if (client->config.webrtc_media_track != NULL) return GZC_ERR_UNSUPPORTED;
  const int rc = h2_pal_webrtc_peer_send_opus(
      client->config.webrtc, (h2_pal_webrtc_peer_t*)peer, opus, opus_len);
  if (rc != H2_PAL_OK && rc != H2_PAL_ERR_WOULD_BLOCK) {
    h2_gizclaw_log_webrtc_rc(client, "peer_send_opus", rc);
  }
  return h2_gzc_media_result(rc);
}

static int h2_gzc_peer_add_ice_server(gzc_rtc_peer_t* peer, gzc_str_t url,
                                      gzc_str_t username,
                                      gzc_str_t credential) {
  h2_gizclaw_client_t* client = h2_gizclaw_client_for_peer(peer);
  if (client == NULL || client->config.webrtc == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  const h2_pal_webrtc_ice_server_t server = {
      .url = {.data = url.data, .len = url.len},
      .username = {.data = username.data, .len = username.len},
      .credential = {.data = credential.data, .len = credential.len},
  };
  int rc = h2_pal_webrtc_peer_add_ice_server(
      client->config.webrtc, (h2_pal_webrtc_peer_t*)peer, &server);
  h2_gizclaw_log_webrtc_rc(client, "peer_add_ice_server", rc);
  return rc == H2_PAL_OK ? GZC_OK
                         : (rc == H2_PAL_ERR_UNSUPPORTED ? GZC_ERR_UNSUPPORTED
                                                         : GZC_ERR_WEBRTC);
}

static int h2_gzc_peer_set_remote_sdp(gzc_rtc_peer_t* peer,
                                      gzc_rtc_sdp_type_t type, gzc_str_t sdp) {
  h2_gizclaw_client_t* client = h2_gizclaw_client_for_peer(peer);
  if (client == NULL || client->config.webrtc == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  h2_pal_webrtc_str_t h2_sdp = {
      .data = sdp.data,
      .len = sdp.len,
  };
  int rc = h2_pal_webrtc_peer_set_remote_sdp(
      client->config.webrtc, (h2_pal_webrtc_peer_t*)peer,
      (h2_pal_webrtc_sdp_type_t)type, h2_sdp);
  h2_gizclaw_log_webrtc_rc(client, "peer_set_remote_sdp", rc);
  return rc == H2_PAL_OK ? GZC_OK : GZC_ERR_WEBRTC;
}

static int h2_gzc_peer_create_data_channel(
    gzc_rtc_peer_t* peer, const gzc_rtc_channel_config_t* config,
    gzc_rtc_channel_t** out_channel) {
  h2_gizclaw_client_t* client = h2_gizclaw_client_for_peer(peer);
  if (client == NULL || client->config.webrtc == NULL || config == NULL ||
      out_channel == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  *out_channel = NULL;
  h2_gizclaw_local_channel_state_t* pending = &client->local_channel_state;
  if (pending->create_in_progress || pending->ready) {
    return GZC_ERR_WEBRTC;
  }
  h2_gizclaw_local_channel_t* local = NULL;
  int reserve_result = h2_gizclaw_reserve_local_channel(client, &local);
  if (reserve_result != GZC_OK) return reserve_result;
  h2_pal_webrtc_channel_config_t h2_config = {
      .label = {.data = config->label.data, .len = config->label.len},
      .ordered = config->ordered ? 1 : 0,
      .reliable = config->reliable ? 1 : 0,
  };
  pending->create_in_progress = true;
  pending->create_label = config->label;
  pending->create_ordered = config->ordered;
  pending->create_reliable = config->reliable;
  h2_pal_webrtc_channel_t* channel = NULL;
  int rc = h2_pal_webrtc_peer_create_data_channel(
      client->config.webrtc, (h2_pal_webrtc_peer_t*)peer, &h2_config, &channel);
  pending->create_in_progress = false;
  pending->create_label = (gzc_str_t){0};
  pending->create_ordered = false;
  pending->create_reliable = false;
  h2_gizclaw_log_webrtc_rc(client, "peer_create_data_channel", rc);
  if (rc != H2_PAL_OK) {
    h2_gizclaw_reset_local_channel_state(client);
    return GZC_ERR_WEBRTC;
  }
  if (pending->ready && pending->channel != channel) {
    h2_gizclaw_dispatch_retained_local_channel_state(client, pending->peer);
  }
  local->channel = (gzc_rtc_channel_t*)channel;
  h2_atomic_store(&local->live_channel, channel);
  *out_channel = (gzc_rtc_channel_t*)channel;
  return GZC_OK;
}

static int h2_gzc_peer_poll(gzc_rtc_peer_t* peer, int timeout_ms) {
  h2_gizclaw_client_t* client = h2_gizclaw_client_for_peer(peer);
  if (client == NULL || client->config.webrtc == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  if (h2_gizclaw_is_canceled(client)) {
    h2_gizclaw_reset_local_channel_state(client);
    return GZC_ERR_CLOSED;
  }
  h2_gizclaw_dispatch_retained_local_channel_state(client,
                                                   (h2_pal_webrtc_peer_t*)peer);
  h2_pal_webrtc_event_t event = {0};
  int rc = h2_pal_webrtc_peer_poll(
      client->config.webrtc, (h2_pal_webrtc_peer_t*)peer, timeout_ms, &event);
  /* GZC owns the overall operation deadline. An idle PAL wait is not a
   * transport failure; errors carried by a successfully dequeued event still
   * propagate below. */
  if (rc == H2_PAL_ERR_TIMEOUT || rc == H2_PAL_ERR_WOULD_BLOCK) {
    return GZC_OK;
  }
  if (rc == H2_PAL_OK) {
    switch (event.kind) {
      case H2_PAL_WEBRTC_EVENT_PEER_STATE:
        h2_gzc_peer_state(client, event.peer, event.peer_state);
        break;
      case H2_PAL_WEBRTC_EVENT_LOCAL_SDP:
        h2_gzc_local_sdp(client, event.peer, event.sdp_type, event.sdp);
        break;
      case H2_PAL_WEBRTC_EVENT_CHANNEL_STATE:
        h2_gzc_channel_state(client, event.peer, event.channel,
                             &event.channel_info, event.channel_state);
        break;
      case H2_PAL_WEBRTC_EVENT_CHANNEL_MESSAGE:
        ++client->inbound_count;
        h2_gzc_channel_message(client, event.peer, event.channel,
                               &event.channel_info, event.data, event.data_len,
                               event.is_text);
        break;
      case H2_PAL_WEBRTC_EVENT_OPUS_FRAME:
        ++client->inbound_count;
        h2_gzc_opus_frame(client, event.peer, event.data, event.data_len);
        break;
      case H2_PAL_WEBRTC_EVENT_WRITABLE:
        h2_gzc_writable(client, event.peer);
        break;
      case H2_PAL_WEBRTC_EVENT_ERROR:
        rc = event.error;
        break;
      default:
        rc = H2_PAL_ERR_FORMAT;
        break;
    }
    h2_pal_webrtc_event_release(&event);
  }
  if (rc != H2_PAL_OK && rc != H2_PAL_ERR_TIMEOUT &&
      rc != H2_PAL_ERR_WOULD_BLOCK) {
    h2_gizclaw_log_webrtc_rc(client, "peer_poll", rc);
  }
  return h2_gzc_media_result(rc);
}

static int h2_gzc_channel_send(gzc_rtc_channel_t* channel, const uint8_t* data,
                               size_t len, bool is_text) {
  h2_gizclaw_client_t* client = h2_gizclaw_client_for_channel(channel);
  if (client == NULL || client->config.webrtc == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  const int rc = h2_pal_webrtc_channel_send(client->config.webrtc,
                                            (h2_pal_webrtc_channel_t*)channel,
                                            data, len, is_text ? 1 : 0);
  h2_gizclaw_provider_completion_t* completion =
      provider_completion_for_channel(client, channel);
  if (completion != NULL) {
    if (rc == H2_PAL_OK && !is_text)
      provider_completion_sent(completion, data, len);
    else if (rc != H2_PAL_ERR_WOULD_BLOCK)
      completion->failed = true;
  }
  bool* blocked = h2_gizclaw_channel_write_blocked(client, channel);
  if (blocked != NULL) *blocked = rc == H2_PAL_ERR_WOULD_BLOCK;
  if (rc != H2_PAL_OK && rc != H2_PAL_ERR_WOULD_BLOCK)
    h2_gizclaw_log_webrtc_rc(client, "channel_send", rc);
  return h2_gzc_media_result(rc);
}

static int h2_gzc_channel_buffered_amount(gzc_rtc_channel_t* channel,
                                          uint64_t* out_bytes) {
  h2_gizclaw_client_t* client = h2_gizclaw_client_for_channel(channel);
  if (client == NULL || client->config.webrtc == NULL || out_bytes == NULL ||
      !h2_gizclaw_channel_is_live(client, channel)) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  /*
   * PAL backends expose backpressure through channel_send(WOULD_BLOCK).
   * The adapter owns no queued bytes; callers retry after peer_poll reports a
   * writable event.
   */
  const bool* blocked = h2_gizclaw_channel_write_blocked(client, channel);
  *out_bytes = blocked != NULL && *blocked ? UINT64_MAX : 0u;
  return GZC_OK;
}

static int h2_gzc_channel_set_buffered_amount_low_threshold(
    gzc_rtc_channel_t* channel, uint64_t bytes) {
  (void)bytes;
  h2_gizclaw_client_t* client = h2_gizclaw_client_for_channel(channel);
  return client != NULL && client->config.webrtc != NULL &&
                 h2_gizclaw_channel_is_live(client, channel)
             ? GZC_OK
             : GZC_ERR_INVALID_ARGUMENT;
}

static void h2_gzc_channel_close(gzc_rtc_channel_t* channel) {
  h2_gizclaw_client_t* client = h2_gizclaw_client_for_channel(channel);
  if (client != NULL && client->config.webrtc != NULL) {
    close_pending_providers(client, channel, H2_PAL_ERR_CLOSED);
    h2_gizclaw_provider_completion_t* completion =
        provider_completion_for_channel(client, channel);
    if (completion != NULL) {
      completion->local_closed = true;
      if (!completion->response_sent) completion->failed = true;
    }
    if (client->local_channel_state.channel ==
        (h2_pal_webrtc_channel_t*)channel) {
      h2_gizclaw_reset_local_channel_state(client);
    }
    h2_gizclaw_local_channel_t* local =
        h2_gizclaw_local_channel_find(client, channel);
    if (local != NULL) {
      /* Keep origin identity until the terminal event retires queued OPENs;
       * close/send lookup must no longer expose the consumed PAL handle. */
      h2_atomic_store(&local->live_channel, NULL);
      local->close_requested = true;
      local->write_blocked = false;
    }
    h2_pal_webrtc_channel_close(client->config.webrtc,
                                (h2_pal_webrtc_channel_t*)channel);
  }
}

#if defined(H2_GIZCLAW_TESTING)
int h2_gizclaw_test_provider_send(h2_pal_webrtc_channel_t* channel,
                                  const uint8_t* data, size_t len) {
  return h2_gzc_channel_send((gzc_rtc_channel_t*)channel, data, len, false);
}

static int test_provider_respond(void* user,
                                 const gzc_rpc_provider_response_t* response) {
  (void)response;
  return *(const int*)user;
}

int h2_gizclaw_test_provider_response(h2_gizclaw_client_t* client,
                                      h2_pal_webrtc_channel_t* channel,
                                      int respond_result) {
  h2_gizclaw_mark_remote_service(client, (gzc_rtc_channel_t*)channel);
  client->provider_channel = (gzc_rtc_channel_t*)channel;
  size_t index = 0;
  while (index < client->config.tool_handler_count &&
         client->tools[index].tool !=
             gizclaw_rpc_v1_ClientTool_CLIENT_TOOL_DEVICE_REBOOT)
    ++index;
  int rc = index == client->config.tool_handler_count
               ? GZC_ERR_UNSUPPORTED
               : h2_gizclaw_tool_bridge(&client->tool_bindings[index],
                                        (gzc_str_t){0}, test_provider_respond,
                                        &respond_result);
  client->provider_channel = NULL;
  return rc;
}

void h2_gizclaw_test_provider_channel_close(h2_gizclaw_client_t* client,
                                            h2_pal_webrtc_channel_t* channel,
                                            bool remote) {
  if (remote)
    h2_gizclaw_dispatch_channel_state(client, NULL, channel, NULL,
                                      H2_PAL_WEBRTC_CHANNEL_CLOSED);
  else
    h2_gzc_channel_close((gzc_rtc_channel_t*)channel);
}
#endif

static void h2_gzc_peer_close(gzc_rtc_peer_t* peer) {
  h2_gizclaw_client_t* client = h2_gizclaw_client_for_peer(peer);
  if (client != NULL && client->config.webrtc != NULL) {
    close_pending_providers(client, NULL, H2_PAL_ERR_CLOSED);
    dispatch_provider_completions(client, H2_PAL_ERR_CLOSED);
    h2_gizclaw_reset_local_channel_state(client);
    client->opus_frame_callback = NULL;
    client->opus_frame_callback_user = NULL;
    client->opus_frame_peer = NULL;
    if (client->config.webrtc_media_track != NULL) {
      (void)h2_pal_webrtc_peer_unset_track(client->config.webrtc,
                                           (h2_pal_webrtc_peer_t*)peer,
                                           client->config.webrtc_media_track);
    }
    h2_pal_webrtc_peer_close(client->config.webrtc,
                             (h2_pal_webrtc_peer_t*)peer);
    if (client->webrtc_peer == (h2_pal_webrtc_peer_t*)peer) {
      client->webrtc_peer = NULL;
    }
    for (h2_gizclaw_local_channel_t* entry =
             h2_atomic_load(&client->local_channels);
         entry != NULL; entry = entry->next) {
      h2_gizclaw_unmark_local_channel(client, entry->channel);
    }
    memset(client->remote_service_channels, 0,
           sizeof(client->remote_service_channels));
    memset(client->remote_channel_write_blocked, 0,
           sizeof(client->remote_channel_write_blocked));
  }
}

int h2_gizclaw_tools_validate_internal(
    const h2_gizclaw_tool_handler_t* handlers, size_t count) {
  if ((count && !handlers) || count > H2_GIZCLAW_TOOL_MANAGEMENT_PASSWORD_RESET)
    return H2_PAL_ERR_INVALID_ARG;
  for (size_t i = 0; i < count; ++i) {
    if (handlers[i].tool < H2_GIZCLAW_TOOL_INFO_GET ||
        (handlers[i].tool > H2_GIZCLAW_TOOL_LUA_APP_RUN &&
         handlers[i].tool < H2_GIZCLAW_TOOL_LUA_APP_UNINSTALL) ||
        handlers[i].tool > H2_GIZCLAW_TOOL_MANAGEMENT_PASSWORD_RESET ||
        !handlers[i].invoke)
      return H2_PAL_ERR_INVALID_ARG;
    for (size_t j = 0; j < i; ++j)
      if (handlers[i].tool == handlers[j].tool) return H2_PAL_ERR_INVALID_ARG;
  }
  return H2_PAL_OK;
}

static int h2_gizclaw_config_valid(const h2_gizclaw_config_t* config) {
  return config != NULL && config->connect_timeout_ms > 0 &&
         config->write_timeout_ms >= 0 && config->allocator != NULL &&
         config->http != NULL && config->webrtc != NULL &&
         config->crypto != NULL && config->time != NULL &&
         config->time->vtable != NULL &&
         config->time->vtable->get_monotonic_ms != NULL &&
         config->server_endpoint.data != NULL &&
         config->private_key.data != NULL;
}

int h2_gizclaw_client_init(const h2_gizclaw_config_t* config,
                           h2_gizclaw_client_t** out_client) {
  return h2_gizclaw_client_init_with_lua_stream_internal(config, NULL,
                                                         out_client);
}

int h2_gizclaw_client_init_with_lua_stream_internal(
    const h2_gizclaw_config_t* config,
    const gzc_rpc_stream_provider_t* provider,
    h2_gizclaw_client_t** out_client) {
  if (!h2_gizclaw_config_valid(config) || out_client == NULL ||
      h2_gizclaw_tools_validate_internal(
          config->tool_handlers, config->tool_handler_count) != H2_PAL_OK ||
      h2_gizclaw_mhs_validate_internal(config->mhs_devices,
                                       config->mhs_device_count) != H2_PAL_OK) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  *out_client = NULL;
  uint64_t monotonic_ms = 0;
  int time_rc = h2_pal_time_get_monotonic_ms(config->time, &monotonic_ms);
  if (time_rc != H2_PAL_OK) {
    return time_rc;
  }
  h2_gizclaw_client_t* client = (h2_gizclaw_client_t*)h2_pal_mem_alloc(
      config->allocator, sizeof(*client));
  if (client == NULL) {
    return H2_PAL_ERR_NO_MEMORY;
  }
  memset(client, 0, sizeof(*client));
  client->config = *config;
  client->platform.userdata = client;
  client->platform.malloc = h2_gzc_malloc;
  client->platform.realloc = h2_gzc_realloc;
  client->platform.free = h2_gzc_free;
  client->platform.time_instant_ms = h2_gzc_time_instant_ms;
  client->platform.time_unix_ms = h2_gzc_time_unix_ms;
  client->platform.random = h2_gzc_random;
  client->platform.log = h2_gzc_log;
  client->crypto.userdata = client;
  client->crypto.keypair_from_private = h2_gzc_keypair_from_private;
  client->crypto.dh = h2_gzc_dh;
  client->crypto.hkdf_sha256 = h2_gzc_hkdf_sha256;
  client->crypto.aead_seal = h2_gzc_aead_seal;
  client->crypto.aead_open = h2_gzc_aead_open;
  client->http.userdata = client;
  client->http.request = h2_gzc_http_request;
  client->http.response_free = h2_gzc_http_response_free;
  client->webrtc.userdata = client;
  client->webrtc.peer_create = h2_gzc_peer_create;
  client->webrtc.peer_start_offer = h2_gzc_peer_start_offer_active;
  client->webrtc.peer_set_remote_sdp = h2_gzc_peer_set_remote_sdp;
  client->webrtc.peer_create_data_channel = h2_gzc_peer_create_data_channel;
  client->webrtc.peer_poll = h2_gzc_peer_poll;
  client->webrtc.channel_send = h2_gzc_channel_send;
  client->webrtc.channel_buffered_amount = h2_gzc_channel_buffered_amount;
  client->webrtc.channel_set_buffered_amount_low_threshold =
      h2_gzc_channel_set_buffered_amount_low_threshold;
  client->webrtc.channel_close = h2_gzc_channel_close;
  client->webrtc.peer_close = h2_gzc_peer_close;
  client->media.struct_size = sizeof(client->media);
  client->media.peer_set_opus_frame_callback =
      h2_gzc_peer_set_opus_frame_callback;
  client->media.peer_send_opus = h2_gzc_peer_send_opus;

  gzc_client_config_t gzc_config;
  memset(&gzc_config, 0, sizeof(gzc_config));
  gzc_config.server_endpoint = gzc_str_from_h2(config->server_endpoint);
  gzc_config.private_key = gzc_str_from_h2(config->private_key);
  gzc_config.platform = &client->platform;
  gzc_config.crypto = &client->crypto;
  gzc_config.http = &client->http;
  gzc_config.webrtc = &client->webrtc;
  gzc_config.cipher_mode = (gzc_cipher_mode_t)config->cipher_mode;
  gzc_config.connect_timeout_ms = config->connect_timeout_ms;
  gzc_config.write_timeout_ms = config->write_timeout_ms == 0
                                    ? config->connect_timeout_ms
                                    : config->write_timeout_ms;
  gzc_config.mhs_read = h2_gizclaw_mhs_bridge;
  gzc_config.mhs_write = h2_gizclaw_mhs_bridge;
  gzc_config.mhs_userdata = client;
  for (size_t i = 0; i < config->tool_handler_count; ++i) {
    client->tool_bindings[i] =
        (h2_gizclaw_tool_binding_t){client, &config->tool_handlers[i]};
    client->tools[i] = (gzc_tool_handler_t){
        (gizclaw_rpc_v1_ClientTool)config->tool_handlers[i].tool,
        h2_gizclaw_tool_bridge, &client->tool_bindings[i]};
  }
  gzc_config.tool_handlers = config->tool_handler_count ? client->tools : NULL;
  gzc_config.tool_handler_count = config->tool_handler_count;
  gzc_config.lua_app_install = provider;
  int rc = gzc_client_create(&gzc_config, &client->gzc);
  if (rc != GZC_OK) {
    h2_pal_mem_free(config->allocator, client);
    return H2_PAL_ERR_INVALID_ARG;
  }
  rc = h2_gizclaw_mhs_register_internal(client->gzc, config->mhs_devices,
                                        config->mhs_device_count,
                                        config->allocator);
  if (rc != GZC_OK) {
    gzc_client_destroy(client->gzc);
    h2_pal_mem_free(config->allocator, client);
    return h2_gizclaw_result_from_gzc(rc);
  }
  rc = gzc_client_set_webrtc_media(client->gzc, &client->media);
  if (rc != GZC_OK) {
    gzc_client_destroy(client->gzc);
    h2_pal_mem_free(config->allocator, client);
    return H2_PAL_ERR_INVALID_STATE;
  }
  rc = gzc_client_set_peer_add_ice_server(client->gzc,
                                          h2_gzc_peer_add_ice_server);
  if (rc != GZC_OK) {
    gzc_client_destroy(client->gzc);
    h2_pal_mem_free(config->allocator, client);
    return H2_PAL_ERR_INVALID_STATE;
  }
  h2_atomic_result_t atomic_result =
      h2_atomic_ptr_init(&client->local_channels, NULL);
  if (atomic_result != H2_ATOMIC_OK) {
    gzc_client_destroy(client->gzc);
    h2_pal_mem_free(config->allocator, client);
    return atomic_result == H2_ATOMIC_UNSUPPORTED ? H2_PAL_ERR_UNSUPPORTED
                                                  : H2_PAL_ERR_NO_MEMORY;
  }
  client->next_conversation_stream_sequence = 1u;
  client->next_client = s_clients;
  s_clients = client;
  *out_client = client;
  return H2_PAL_OK;
}

int h2_gizclaw_client_connect(h2_gizclaw_client_t* client) {
  if (client == NULL || client->gzc == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  if (client->terminal_closed) {
    return H2_PAL_ERR_CLOSED;
  }
  const char* stage = "client_connect";
  int rc = gzc_client_connect(client->gzc);
  if (rc == GZC_OK) {
    stage = "event_stream_open";
    rc = gzc_event_stream_open(client->gzc, client->config.connect_timeout_ms,
                               &client->events);
    if (rc != GZC_OK) {
      (void)gzc_client_close(client->gzc);
    }
  }
  if (rc != GZC_OK) {
    h2_gizclaw_log_error(client, stage, rc);
    h2_gizclaw_release_event_handle(client);
  }
  return h2_gizclaw_result_from_gzc(rc);
}

int h2_gizclaw_client_poll(h2_gizclaw_client_t* client, int timeout_ms) {
  if (client == NULL || client->gzc == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  if (client->terminal_closed) {
    return H2_PAL_ERR_CLOSED;
  }
  if (client->event_handler != NULL) {
    const int event_rc =
        h2_gizclaw_client_dispatch_event(client, 0, NULL, NULL);
    if (event_rc != H2_PAL_OK && event_rc != H2_PAL_ERR_TIMEOUT &&
        event_rc != H2_PAL_ERR_WOULD_BLOCK) {
      return event_rc;
    }
  }
  int rc;
#if defined(H2_GIZCLAW_TESTING)
  if (s_test_client_poll != NULL) {
    rc = s_test_client_poll(s_test_client_poll_user, client->gzc, timeout_ms);
  } else
#endif
  {
    rc = gzc_client_poll(client->gzc, timeout_ms);
  }
  if ((rc == GZC_OK || rc == GZC_ERR_WOULD_BLOCK || rc == GZC_ERR_TIMEOUT) &&
      client->peer_unresponsive) {
    if (client->config.log != NULL)
      (void)h2_pal_log_write(client->config.log, H2_PAL_LOG_WARN, "gizclaw",
                             "stage=peer_unresponsive request timed out with "
                             "nothing received");
    rc = GZC_ERR_CLOSED;
  }
  if (rc != GZC_OK) {
    h2_gizclaw_log_error(client, "poll", rc);
    if (rc == GZC_ERR_CLOSED) {
      client->terminal_closed = true;
      h2_gizclaw_release_event_handle(client);
    }
  }
  /* Each channel needs its own accepted EOS and local close evidence. */
  dispatch_provider_completions(client, h2_gizclaw_result_from_gzc(rc));
  return h2_gizclaw_result_from_gzc(rc);
}

int h2_gizclaw_client_rpc_request_start(
    h2_gizclaw_client_t* client, h2_gizclaw_rpc_method_t method,
    h2_gizclaw_rpc_bytes_t params_payload, uint32_t timeout_ms,
    h2_gizclaw_rpc_request_t** out_request) {
  if (out_request != NULL) {
    *out_request = NULL;
  }
  if (client == NULL || client->gzc == NULL || method <= 0 ||
      timeout_ms == 0u || timeout_ms > INT32_MAX || out_request == NULL ||
      (params_payload.len > 0u && params_payload.data == NULL)) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  h2_gizclaw_rpc_request_t* request =
      h2_pal_mem_alloc(client->config.allocator, sizeof(*request));
  if (request == NULL) {
    return H2_PAL_ERR_NO_MEMORY;
  }
  memset(request, 0, sizeof(*request));
  request->allocator = client->config.allocator;
  request->client = client;
  request->inbound_at_start = client->inbound_count;
  const gzc_rpc_request_options_t options = {
      .on_complete = h2_gizclaw_rpc_complete,
      .complete_userdata = request,
  };
  const int rc = gzc_rpc_request_start(
      client->gzc, 0u, (gizclaw_rpc_v1_RpcMethod)method,
      gzc_str_from_parts((const char*)params_payload.data, params_payload.len),
      (int)timeout_ms, &options, &request->gzc);
  if (rc != GZC_OK) {
    h2_pal_mem_free(request->allocator, request);
    return h2_gizclaw_result_from_gzc(rc);
  }
  *out_request = request;
  return H2_PAL_OK;
}

int h2_gizclaw_rpc_request_result(h2_gizclaw_rpc_request_t* request,
                                  h2_gizclaw_rpc_response_t* out_response) {
  if (request == NULL || request->gzc == NULL || out_response == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  memset(out_response, 0, sizeof(*out_response));
  if (request->stream_error != H2_PAL_OK) return request->stream_error;
  if (!request->completion_notified) return H2_PAL_ERR_WOULD_BLOCK;
  if (request->completion_status != GZC_OK)
    return h2_gizclaw_result_from_gzc(request->completion_status);
  gzc_rpc_response_t response;
  memset(&response, 0, sizeof(response));
  int rc = gzc_rpc_request_result(request->gzc, &response);
  if (rc != GZC_OK) {
    return rpc_record_sdk_result(request, rc);
  }
  out_response->has_error = response.has_error;
  out_response->error_code = response.error.code;
  out_response->result_payload_len = response.result_payload.len;
  out_response->error_message_len = response.error.message.len;
  if (response.result_payload.len > 0u) {
    out_response->result_payload =
        h2_pal_mem_alloc(request->allocator, response.result_payload.len);
    if (out_response->result_payload == NULL) {
      memset(out_response, 0, sizeof(*out_response));
      return H2_PAL_ERR_NO_MEMORY;
    }
    memcpy(out_response->result_payload, response.result_payload.data,
           response.result_payload.len);
  }
  if (response.error.message.len > 0u) {
    out_response->error_message =
        h2_pal_mem_alloc(request->allocator, response.error.message.len);
    if (out_response->error_message == NULL) {
      h2_pal_mem_free(request->allocator, out_response->result_payload);
      memset(out_response, 0, sizeof(*out_response));
      return H2_PAL_ERR_NO_MEMORY;
    }
    memcpy(out_response->error_message, response.error.message.data,
           response.error.message.len);
  }
  if (response.error.reason.len > 0u) {
    out_response->error_reason =
        h2_pal_mem_alloc(request->allocator, response.error.reason.len);
    if (out_response->error_reason == NULL) {
      h2_pal_mem_free(request->allocator, out_response->result_payload);
      h2_pal_mem_free(request->allocator, out_response->error_message);
      memset(out_response, 0, sizeof(*out_response));
      return H2_PAL_ERR_NO_MEMORY;
    }
    memcpy(out_response->error_reason, response.error.reason.data,
           response.error.reason.len);
    out_response->error_reason_len = response.error.reason.len;
  }
  return H2_PAL_OK;
}

void h2_gizclaw_rpc_diagnostic_internal(const h2_gizclaw_rpc_request_t* request,
                                        h2_gizclaw_rpc_diagnostic_t* out) {
  *out = (h2_gizclaw_rpc_diagnostic_t){0};
  if (request == NULL) return;
  *out = (h2_gizclaw_rpc_diagnostic_t){
      .available = true,
      .completion_seen = request->completion_notified,
      .completion_gzc_rc = request->completion_status,
      .error_seen = request->sdk_error_seen,
      .error_gzc_rc = request->sdk_error,
  };
}

static int rpc_record_sdk_result(h2_gizclaw_rpc_request_t* request, int rc) {
  if (rc != GZC_OK && rc != GZC_ERR_WOULD_BLOCK) {
    request->sdk_error_seen = true;
    request->sdk_error = rc;
  }
  return h2_gizclaw_result_from_gzc(rc);
}

void h2_gizclaw_rpc_request_set_complete_handler(
    h2_gizclaw_rpc_request_t* request, h2_gizclaw_rpc_complete_fn on_complete,
    void* user) {
  if (request == NULL) return;
  request->on_complete = on_complete;
  request->complete_user = user;
  if (on_complete != NULL && request->completion_notified)
    on_complete(user, h2_gizclaw_result_from_gzc(request->completion_status));
}

void h2_gizclaw_rpc_request_cancel(h2_gizclaw_rpc_request_t* request) {
  if (request != NULL) {
    gzc_rpc_request_cancel(request->gzc);
  }
}

void h2_gizclaw_rpc_request_destroy(h2_gizclaw_rpc_request_t* request) {
  if (request == NULL) {
    return;
  }
  gzc_rpc_request_destroy(request->gzc);
  h2_pal_mem_free(request->allocator, request);
}

static int h2_gizclaw_deliver_stream_event(
    h2_gizclaw_rpc_request_t* request,
    const h2_gizclaw_rpc_stream_event_t* event) {
  if (request->stream_error != H2_PAL_OK) return GZC_ERR_RPC;
  const int rc = request->on_stream_event(request->stream_user, event);
  if (rc == H2_PAL_OK) return GZC_OK;
  /* SDK and PAL errors overlap numerically but have different meanings.
   * The pinned SDK cannot replay a callback that returns WOULD_BLOCK: reject
   * it as an I/O failure instead of leaving an already-terminal RPC pending. */
  request->stream_error = rc == H2_PAL_ERR_WOULD_BLOCK || rc > H2_PAL_OK
                              ? H2_PAL_ERR_IO
                              : (h2_pal_result_t)rc;
  return GZC_ERR_RPC;
}

static int h2_gizclaw_stream_frame(void* user, const gzc_rpc_frame_t* frame) {
  h2_gizclaw_rpc_request_t* request = user;
  if (request == NULL || frame == NULL || request->on_stream_event == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  if (frame->type == GZC_RPC_FRAME_EOS) {
    h2_gizclaw_rpc_stream_event_t event = {
        .kind = H2_GIZCLAW_RPC_STREAM_EOS,
    };
    return h2_gizclaw_deliver_stream_event(request, &event);
  }
  h2_gizclaw_rpc_stream_event_t event;
  memset(&event, 0, sizeof(event));
  if (!request->saw_stream_response) {
    gzc_rpc_response_t response;
    memset(&response, 0, sizeof(response));
    int rc = gzc_rpc_decode_response_envelope(
        gzc_str_from_parts((const char*)frame->data, frame->len), &response);
    if (rc != GZC_OK) {
      (void)rpc_record_sdk_result(request, rc);
      return rc;
    }
    event.kind = H2_GIZCLAW_RPC_STREAM_RESPONSE;
    event.result_payload = (h2_gizclaw_rpc_bytes_t){
        .data = (const uint8_t*)response.result_payload.data,
        .len = response.result_payload.len,
    };
    event.has_error = response.has_error;
    event.error_code = response.error.code;
    event.error_message = (h2_gizclaw_rpc_bytes_t){
        .data = (const uint8_t*)response.error.message.data,
        .len = response.error.message.len,
    };
    request->saw_stream_response = true;
  } else {
    event.kind = H2_GIZCLAW_RPC_STREAM_DATA;
    event.data = (h2_gizclaw_rpc_bytes_t){
        .data = frame->data,
        .len = frame->len,
    };
  }
  return h2_gizclaw_deliver_stream_event(request, &event);
}

#if defined(H2_GIZCLAW_TESTING)
void h2_gizclaw_test_rpc_complete_on_client(h2_gizclaw_client_t* client,
                                            int status, bool inbound) {
  h2_gizclaw_rpc_request_t request = {0};
  request.gzc = (gzc_rpc_request_t*)&request;
  request.client = client;
  request.inbound_at_start = client->inbound_count;
  if (inbound) ++client->inbound_count;
  h2_gizclaw_rpc_complete(&request, request.gzc, status);
}

bool h2_gizclaw_test_rpc_diagnostic(void) {
  h2_gizclaw_rpc_request_t request = {0};
  request.gzc = (gzc_rpc_request_t*)&request;
  h2_gizclaw_rpc_diagnostic_t before, after;
  h2_gizclaw_rpc_diagnostic_internal(&request, &before);
  if (!before.available || before.completion_seen || before.error_seen)
    return false;
  (void)rpc_record_sdk_result(&request, GZC_ERR_WOULD_BLOCK);
  h2_gizclaw_rpc_diagnostic_internal(&request, &before);
  if (before.error_seen) return false;
  (void)rpc_record_sdk_result(&request, GZC_ERR_TIMEOUT);
  h2_gizclaw_rpc_complete(&request, request.gzc, GZC_ERR_TIMEOUT);
  h2_gizclaw_rpc_diagnostic_internal(&request, &before);
  /* A later cleanup notification cannot mutate a copied diagnostic. */
  h2_gizclaw_rpc_complete(&request, request.gzc, GZC_ERR_CLOSED);
  h2_gizclaw_rpc_diagnostic_internal(&request, &after);
  return before.completion_seen &&
         before.completion_gzc_rc == GZC_ERR_TIMEOUT && before.error_seen &&
         before.error_gzc_rc == GZC_ERR_TIMEOUT &&
         after.completion_gzc_rc == GZC_ERR_CLOSED;
}

static int test_stream_failure(void* user,
                               const h2_gizclaw_rpc_stream_event_t* event) {
  (void)event;
  return *(const int*)user;
}

int h2_gizclaw_test_stream_failure_result(int pal_error, bool eos,
                                          int* out_sdk_result) {
  h2_gizclaw_rpc_request_t request = {
      .on_stream_event = test_stream_failure,
      .stream_user = &pal_error,
      .saw_stream_response = true,
  };
  if (pal_error == H2_PAL_OK || out_sdk_result == NULL)
    return H2_PAL_ERR_INVALID_ARG;
  /* Error result must be returned without touching the SDK handle. */
  request.gzc = (gzc_rpc_request_t*)&request;
  const gzc_rpc_frame_t frame = {
      .type = eos ? GZC_RPC_FRAME_EOS : GZC_RPC_FRAME_BINARY,
  };
  *out_sdk_result = h2_gizclaw_stream_frame(&request, &frame);
  h2_gizclaw_rpc_response_t response;
  return h2_gizclaw_rpc_request_result(&request, &response);
}
#endif

int h2_gizclaw_client_rpc_request_start_stream(
    h2_gizclaw_client_t* client, h2_gizclaw_rpc_method_t method,
    h2_gizclaw_rpc_bytes_t params_payload, uint32_t timeout_ms,
    h2_gizclaw_rpc_stream_fn on_event, void* user,
    h2_gizclaw_rpc_request_t** out_request) {
  if (out_request != NULL) *out_request = NULL;
  if (client == NULL || client->gzc == NULL || method <= 0 ||
      timeout_ms == 0u || timeout_ms > INT32_MAX || on_event == NULL ||
      out_request == NULL ||
      (params_payload.len > 0u && params_payload.data == NULL)) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  h2_gizclaw_rpc_request_t* request =
      h2_pal_mem_alloc(client->config.allocator, sizeof(*request));
  if (request == NULL) return H2_PAL_ERR_NO_MEMORY;
  memset(request, 0, sizeof(*request));
  request->allocator = client->config.allocator;
  request->client = client;
  request->inbound_at_start = client->inbound_count;
  request->on_stream_event = on_event;
  request->stream_user = user;
  const gzc_rpc_request_options_t options = {
      .on_complete = h2_gizclaw_rpc_complete,
      .complete_userdata = request,
  };
  const int rc = gzc_rpc_request_start_stream(
      client->gzc, 0u, (gizclaw_rpc_v1_RpcMethod)method,
      gzc_str_from_parts((const char*)params_payload.data, params_payload.len),
      (int)timeout_ms, h2_gizclaw_stream_frame, request, &options,
      &request->gzc);
  if (rc != GZC_OK) {
    h2_pal_mem_free(request->allocator, request);
    return h2_gizclaw_result_from_gzc(rc);
  }
  *out_request = request;
  return H2_PAL_OK;
}

int h2_gizclaw_rpc_request_write(h2_gizclaw_rpc_request_t* request,
                                 const uint8_t* data, size_t len) {
  if (request == NULL || request->gzc == NULL) return H2_PAL_ERR_INVALID_ARG;
  return rpc_record_sdk_result(request,
                               gzc_rpc_request_write(request->gzc, data, len));
}

int h2_gizclaw_rpc_request_finish_write(h2_gizclaw_rpc_request_t* request) {
  if (request == NULL || request->gzc == NULL) return H2_PAL_ERR_INVALID_ARG;
  return rpc_record_sdk_result(request,
                               gzc_rpc_request_finish_write(request->gzc));
}

int h2_gizclaw_client_close(h2_gizclaw_client_t* client) {
  if (client == NULL || client->gzc == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  close_pending_providers(client, NULL, H2_PAL_ERR_CLOSED);
  dispatch_provider_completions(client, H2_PAL_ERR_CLOSED);
  client->terminal_closed = true;
  h2_gizclaw_reset_local_channel_state(client);
  h2_gizclaw_release_event_handle(client);
  int rc = gzc_client_close(client->gzc);
  return rc == GZC_OK ? H2_PAL_OK : H2_PAL_ERR_IO;
}

void h2_gizclaw_client_deinit(h2_gizclaw_client_t* client) {
  if (client == NULL) {
    return;
  }
  close_pending_providers(client, NULL, H2_PAL_ERR_CLOSED);
  dispatch_provider_completions(client, H2_PAL_ERR_CLOSED);
  const h2_pal_mem_api_t* allocator = client->config.allocator;
  if (client->gzc != NULL) {
    h2_gizclaw_reset_local_channel_state(client);
    h2_gizclaw_release_event_handle(client);
    gzc_client_destroy(client->gzc);
    client->gzc = NULL;
  }
  h2_gizclaw_client_t** cursor = &s_clients;
  while (*cursor != NULL && *cursor != client) {
    cursor = &(*cursor)->next_client;
  }
  if (*cursor == client) {
    *cursor = client->next_client;
  }
#if defined(H2_GIZCLAW_TESTING)
  if (s_test_webrtc_client == client) {
    s_test_webrtc_client = NULL;
  }
#endif
  h2_gizclaw_local_channel_t* entry = h2_atomic_load(&client->local_channels);
  while (entry != NULL) {
    h2_gizclaw_local_channel_t* next = entry->next;
    h2_atomic_ptr_destroy(&entry->live_channel);
    h2_pal_mem_free(allocator, entry);
    entry = next;
  }
  h2_atomic_ptr_destroy(&client->local_channels);
  h2_pal_mem_free(allocator, client);
}

#if defined(H2_GIZCLAW_TESTING)
const gzc_webrtc_vtable_t* h2_gizclaw_test_webrtc_api(
    h2_gizclaw_client_t* client) {
  return &client->webrtc;
}

bool h2_gizclaw_test_media_registered(h2_gizclaw_client_t* client) {
  return client != NULL && client->media.struct_size == sizeof(client->media) &&
         client->media.peer_set_opus_frame_callback != NULL &&
         client->media.peer_send_opus != NULL;
}

int h2_gizclaw_test_peer_create(h2_gizclaw_client_t* client,
                                h2_pal_webrtc_peer_t** out_peer) {
  if (client == NULL || out_peer == NULL) return GZC_ERR_INVALID_ARGUMENT;
  const gzc_webrtc_callbacks_t callbacks = {0};
  return h2_gzc_peer_create(client, &callbacks, (gzc_rtc_peer_t**)out_peer);
}

int h2_gizclaw_test_media_send_opus(h2_gizclaw_client_t* client,
                                    gzc_rtc_peer_t* peer, const uint8_t* opus,
                                    size_t opus_len) {
  if (client == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  s_test_webrtc_client = client;
  return h2_gzc_peer_send_opus(peer, opus, opus_len);
}

int h2_gizclaw_test_peer_poll(h2_gizclaw_client_t* client,
                              h2_pal_webrtc_peer_t* peer, int timeout_ms) {
  h2_gizclaw_client_t* previous = s_test_webrtc_client;
  s_test_webrtc_client = client;
  const int rc = h2_gzc_peer_poll((gzc_rtc_peer_t*)peer, timeout_ms);
  s_test_webrtc_client = previous;
  return rc;
}

int h2_gizclaw_test_media_set_opus_frame_callback(
    h2_gizclaw_client_t* client, gzc_rtc_peer_t* peer,
    gzc_rtc_opus_frame_cb callback, void* callback_user) {
  if (client == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  s_test_webrtc_client = client;
  return h2_gzc_peer_set_opus_frame_callback(peer, callback, callback_user);
}

void h2_gizclaw_test_media_emit_opus(h2_gizclaw_client_t* client,
                                     gzc_rtc_peer_t* peer, const uint8_t* opus,
                                     size_t opus_len) {
  h2_gzc_opus_frame(client, (h2_pal_webrtc_peer_t*)peer, opus, opus_len);
}

void h2_gizclaw_test_media_close_peer(h2_gizclaw_client_t* client,
                                      gzc_rtc_peer_t* peer) {
  if (client == NULL) {
    return;
  }
  s_test_webrtc_client = client;
  h2_gzc_peer_close(peer);
}

int h2_gizclaw_test_try_write_bytes(h2_gizclaw_client_t* client,
                                    h2_pal_webrtc_channel_t* channel,
                                    const uint8_t* data, size_t len,
                                    size_t* offset, bool* blocked) {
  if (client == NULL) {
    return GZC_ERR_INVALID_ARGUMENT;
  }
  s_test_webrtc_client = client;
  client->webrtc_peer = (h2_pal_webrtc_peer_t*)(uintptr_t)1u;
  h2_gizclaw_local_channel_t* local = NULL;
  int rc = h2_gizclaw_reserve_local_channel(client, &local);
  if (rc != GZC_OK) return rc;
  local->channel = (gzc_rtc_channel_t*)channel;
  h2_atomic_store(&local->live_channel, channel);
  rc = gzc_client_try_write_bytes_internal(
      client->gzc, (gzc_rtc_channel_t*)channel, data, len, offset, blocked, 1u);
  h2_gizclaw_unmark_local_channel(client, (gzc_rtc_channel_t*)channel);
  return rc;
}
#endif

void h2_gizclaw_client_set_local_internal(h2_gizclaw_client_t* client,
                                          h2_gizclaw_service_t* service) {
  if (client) client->local_service = service;
}
