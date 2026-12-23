#include "gzc_common.h"
#include "gzc_telemetry.h"
#include "h2_pal_unsupported.h"
#include "h2_desktop_platform.h"
#include "h2_gizclaw_conversation.h"
#include "h2_gizclaw_debug.h"
#include "h2_gizclaw_device_internal.h"
#include "h2_gizclaw_firmware.h"
#include "h2_gizclaw_internal.h"
#include "h2_gizclaw_mhs_internal.h"
#include "h2_gizclaw_ota.h"
#include "h2_gizclaw_pcm_track.h"
#include "h2_gizclaw_player.h"
#include "h2_gizclaw_profile.h"
#include "h2_gizclaw_registration.h"
#include "h2_gizclaw_service_internal.h"
#include "h2_gizclaw_session.h"
#include "h2_gizclaw_session_internal.h"
#include "h2_gizclaw_social.h"
#include "h2_gizclaw_task_names.h"
#include "h2_gizclaw_telemetry.h"
#include "h2_gizclaw_workflow.h"
#include "h2_gizclaw_workspace.h"
#include "h2_runtime.h"
#include "h2_runtime_test.h"
#include "h2_app_test_periph.h"
#include "payload/ai.pb.h"
#include "payload/firmware.pb.h"
#include "payload/mhs_v0.pb.h"
#include "payload/social.pb.h"
#include "payload/system.pb.h"
#include "payload/workspace.pb.h"
#include "pb_decode.h"
#include "pb_encode.h"
#ifdef H2_GIZCLAW_PLAYER_LIVE
#include "h2_corehttp.h"
#include "h2_desktop_app_support_c.h"
#include <math.h>
#include <signal.h>
#include <strings.h>
#endif

#include "ogg_opus_fixture.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include "h2_atomic.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Internal RPC test vtables include the optional SDK completion hook. */

typedef struct test_env {
  h2_atomic_uint_t init_count;
  h2_atomic_uint_t connect_count;
  h2_atomic_uint_t poll_count;
  h2_atomic_uint_t event_handler_count;
  h2_atomic_uint_t event_dispatch_count;
  h2_atomic_uint_t event_callback_count;
  h2_atomic_uint_t close_count;
  h2_atomic_uint_t deinit_count;
  h2_atomic_uint_t cleanup_count;
  h2_atomic_uint_t run_count;
  h2_atomic_uint_t run_exit_count;
  h2_atomic_uint_t async_start_count;
  h2_atomic_uint_t async_poll_count;
  h2_atomic_uint_t rpc_start_count;
  h2_atomic_uint_t rpc_result_count;
  h2_atomic_uint_t rpc_destroy_count;
  h2_atomic_uint_t prepare_count;
  h2_atomic_uint_t progress_call_count;
  h2_atomic_uint_t progress_callback_count;
  h2_atomic_uint_t progress_exit_count;
  h2_atomic_bool_t run_gate;
  h2_atomic_bool_t connect_gate;
  bool reject_closed_receives;
  h2_atomic_ptr_t closed_queue;
  h2_atomic_bool_t event_dispatch_gate;
  h2_atomic_bool_t event_emitted;
  h2_atomic_bool_t original_cancel;
  h2_atomic_bool_t disconnect;
  h2_pal_result_t init_result;
  h2_pal_result_t connect_result;
  h2_pal_result_t poll_result;
  h2_pal_result_t event_dispatch_result;
  h2_pal_result_t prepare_result;
  h2_pal_result_t progress_result;
  h2_pal_result_t progress_call_result;
  h2_gizclaw_client_event_sink_fn installed_event_handler;
  void* installed_event_user;
  h2_gizclaw_cancel_fn installed_client_cancel;
  void* installed_client_cancel_user;
  bool release_in_completion;
  h2_gizclaw_service_t* service;
  h2_gizclaw_operation_t* cancel_from_progress;
  uint64_t completed[8];
  h2_gizclaw_operation_terminal_kind_t terminal_kinds[8];
  h2_pal_result_t completion_results[8];
  h2_atomic_size_t completion_count;
  pthread_t app_thread;
  h2_atomic_uint_t terminal_count;
  h2_pal_result_t terminal_result;
  h2_atomic_bool_t sync_rpc_returned;
  h2_pal_result_t sync_rpc_result;
  h2_gizclaw_req_t* sync_rpc;
  h2_atomic_uint_t rpc_callback_count;
  h2_gizclaw_rpc_method_t expected_method;
  const uint8_t* expected_payload;
  size_t expected_payload_len;
  const uint8_t* response_payload;
  size_t response_payload_len;
  h2_pal_result_t rpc_result;
  bool rpc_remote_error;
  h2_atomic_size_t clock_ms;
  unsigned retry_mode;
} test_env_t;

/* RPC timing fakes override monotonic time but retain a calibrated wall clock.
 */
static h2_pal_result_t fake_valid_wall(void* user, uint64_t* out) {
  (void)user;
  return h2_pal_time_get_wall_ms(h2_desktop_platform_time_api(), out);
}

static h2_pal_result_t fake_valid_wall_status(void* user,
                                              h2_pal_time_wall_status_t* out) {
  (void)user;
  return h2_pal_time_get_wall_status(h2_desktop_platform_time_api(), out);
}

static test_env_t* s_env;
static h2_atomic_uint_t s_queue_send_timeout_ms;
static h2_atomic_uint_t s_runtime_notify_count;

static void fake_runtime_notify(h2_runtime_t* runtime) {
  assert(runtime == (h2_runtime_t*)s_env);
  h2_atomic_fetch_add_explicit(&s_runtime_notify_count, 1u, H2_ATOMIC_RELEASE);
}

static int test_queue_create(void* user, const h2_pal_queue_config_t* config,
                             h2_pal_queue_t** out_queue) {
  (void)user;
  return h2_pal_queue_create(h2_desktop_platform_queue_api(), config,
                             out_queue);
}

static void test_queue_destroy(void* user, h2_pal_queue_t* queue) {
  (void)user;
  h2_pal_queue_destroy(h2_desktop_platform_queue_api(), queue);
}

static int test_queue_send(void* user, h2_pal_queue_t* queue, const void* item,
                           uint32_t timeout_ms) {
  (void)user;
  h2_atomic_store_explicit(&s_queue_send_timeout_ms, timeout_ms,
                           H2_ATOMIC_RELEASE);
  return h2_pal_queue_send(h2_desktop_platform_queue_api(), queue, item,
                           timeout_ms);
}

static int test_queue_send_latest(void* user, h2_pal_queue_t* queue,
                                  const void* item) {
  (void)user;
  return h2_pal_queue_send_latest(h2_desktop_platform_queue_api(), queue, item);
}

static int test_queue_recv(void* user, h2_pal_queue_t* queue, void* out_item,
                           uint32_t timeout_ms) {
  (void)user;
  if (s_env->reject_closed_receives &&
      h2_atomic_load_explicit(&s_env->closed_queue, H2_ATOMIC_ACQUIRE) == queue)
    return H2_PAL_ERR_CLOSED;
  return h2_pal_queue_recv(h2_desktop_platform_queue_api(), queue, out_item,
                           timeout_ms);
}

static int test_queue_reset(void* user, h2_pal_queue_t* queue) {
  (void)user;
  return h2_pal_queue_reset(h2_desktop_platform_queue_api(), queue);
}

static int test_queue_close(void* user, h2_pal_queue_t* queue) {
  (void)user;
  h2_atomic_store_explicit(&s_env->closed_queue, queue, H2_ATOMIC_RELEASE);
  return h2_pal_queue_close(h2_desktop_platform_queue_api(), queue);
}

static const h2_pal_queue_vtable_t s_queue_vtable = {
    .create = test_queue_create,
    .destroy = test_queue_destroy,
    .send = test_queue_send,
    .send_latest = test_queue_send_latest,
    .recv = test_queue_recv,
    .reset = test_queue_reset,
    .close = test_queue_close,
};

static const h2_pal_queue_api_t s_queue_api = {
    .vtable = &s_queue_vtable,
};

static h2_pal_result_t fake_client_init(const h2_gizclaw_config_t* config,
                                        h2_gizclaw_client_t** out_client) {
  assert(config != NULL);
  assert(config->cancel_requested != NULL);
  s_env->installed_client_cancel = config->cancel_requested;
  s_env->installed_client_cancel_user = config->cancel_user;
  h2_atomic_fetch_add_explicit(&s_env->init_count, 1u, H2_ATOMIC_RELAXED);
  if (s_env->init_result != H2_PAL_OK) return s_env->init_result;
  *out_client = (h2_gizclaw_client_t*)s_env;
  return H2_PAL_OK;
}

static h2_pal_result_t fake_client_connect(h2_gizclaw_client_t* client) {
  assert(client == (h2_gizclaw_client_t*)s_env);
  h2_atomic_fetch_add_explicit(&s_env->connect_count, 1u, H2_ATOMIC_RELAXED);
  while (!h2_atomic_load_explicit(&s_env->connect_gate, H2_ATOMIC_ACQUIRE)) {
    if (s_env->installed_client_cancel(s_env->installed_client_cancel_user))
      return H2_PAL_ERR_CLOSED;
    sched_yield();
  }
  return s_env->connect_result;
}

static h2_pal_result_t fake_client_poll(h2_gizclaw_client_t* client,
                                        int timeout_ms) {
  assert(client == (h2_gizclaw_client_t*)s_env);
  assert(timeout_ms > 0);
  h2_atomic_fetch_add_explicit(&s_env->poll_count, 1u, H2_ATOMIC_RELAXED);
  return h2_atomic_load(&s_env->disconnect) ? H2_PAL_ERR_CLOSED
                                            : s_env->poll_result;
}

static h2_pal_result_t fake_client_set_event_handler(
    h2_gizclaw_client_t* client, h2_gizclaw_client_event_sink_fn on_event,
    void* event_user) {
  assert(client == (h2_gizclaw_client_t*)s_env);
  assert(on_event != NULL);
  assert(event_user != NULL);
  s_env->installed_event_handler = on_event;
  s_env->installed_event_user = event_user;
  h2_atomic_fetch_add_explicit(&s_env->event_handler_count, 1u,
                               H2_ATOMIC_RELAXED);
  return H2_PAL_OK;
}

static h2_pal_result_t fake_client_dispatch_event(h2_gizclaw_client_t* client) {
  assert(client == (h2_gizclaw_client_t*)s_env);
  h2_atomic_fetch_add_explicit(&s_env->event_dispatch_count, 1u,
                               H2_ATOMIC_RELAXED);
  while (!h2_atomic_load_explicit(&s_env->event_dispatch_gate,
                                  H2_ATOMIC_ACQUIRE)) {
    sched_yield();
  }
  if (s_env->installed_event_handler != NULL &&
      !h2_atomic_load_explicit(&s_env->event_emitted, H2_ATOMIC_ACQUIRE)) {
    h2_pal_result_t rc = s_env->installed_event_handler(
        s_env->installed_event_user,
        &(h2_gizclaw_client_event_t){
            .kind = H2_GIZCLAW_CLIENT_EVENT_WORKSPACE_HISTORY_UPDATED,
            .workspace_name = {.data = "workspace", .len = 9u},
            .last_updated_at_unix_ms = 123u,
        });
    if (rc != H2_PAL_OK) return rc;
    h2_atomic_store_explicit(&s_env->event_emitted, true, H2_ATOMIC_RELEASE);
  }
  return s_env->event_dispatch_result;
}

static h2_pal_result_t fake_client_close(h2_gizclaw_client_t* client) {
  assert(client == (h2_gizclaw_client_t*)s_env);
  h2_atomic_fetch_add_explicit(&s_env->close_count, 1u, H2_ATOMIC_RELAXED);
  return H2_PAL_OK;
}

static void fake_client_deinit(h2_gizclaw_client_t* client) {
  assert(client == (h2_gizclaw_client_t*)s_env);
  h2_atomic_fetch_add_explicit(&s_env->deinit_count, 1u, H2_ATOMIC_RELAXED);
}

static void cleanup_client(void* user, h2_gizclaw_client_t* client) {
  test_env_t* env = user;
  assert(client == (h2_gizclaw_client_t*)env);
  assert(!pthread_equal(pthread_self(), env->app_thread));
  assert(h2_atomic_load_explicit(&env->close_count, H2_ATOMIC_ACQUIRE) == 0u);
  h2_atomic_fetch_add_explicit(&env->cleanup_count, 1u, H2_ATOMIC_RELEASE);
}

static const h2_gizclaw_service_client_ops_t s_client_ops = {
    .init = fake_client_init,
    .connect = fake_client_connect,
    .poll = fake_client_poll,
    .set_event_handler = fake_client_set_event_handler,
    .dispatch_event = fake_client_dispatch_event,
    .close = fake_client_close,
    .deinit = fake_client_deinit,
};

static int fake_rpc_start(h2_gizclaw_client_t* client,
                          h2_gizclaw_rpc_method_t method,
                          h2_gizclaw_rpc_bytes_t params_payload,
                          uint32_t timeout_ms,
                          h2_gizclaw_rpc_request_t** out_request) {
  assert(client == (h2_gizclaw_client_t*)s_env);
  assert(method == H2_GIZCLAW_RPC_SERVER_WORKFLOW_GET);
  assert(params_payload.len == 3u);
  assert(memcmp(params_payload.data, "req", 3u) == 0);
  assert(timeout_ms > 0u && timeout_ms <= 1234u);
  h2_atomic_fetch_add_explicit(&s_env->rpc_start_count, 1u, H2_ATOMIC_RELEASE);
  *out_request = (h2_gizclaw_rpc_request_t*)s_env;
  return H2_PAL_OK;
}

static int fake_rpc_result(h2_gizclaw_rpc_request_t* request,
                           h2_gizclaw_rpc_response_t* out_response) {
  assert(request == (h2_gizclaw_rpc_request_t*)s_env);
  const unsigned count = h2_atomic_fetch_add_explicit(&s_env->rpc_result_count,
                                                      1u, H2_ATOMIC_RELEASE) +
                         1u;
  if (count < 2u) return H2_PAL_ERR_WOULD_BLOCK;
  const h2_pal_mem_api_t* allocator =
      s_env->service->config.client_config->allocator;
  uint8_t* payload = h2_pal_mem_alloc(allocator, 3u);
  assert(payload != NULL);
  memcpy(payload, "rsp", 3u);
  *out_response = (h2_gizclaw_rpc_response_t){
      .result_payload = payload,
      .result_payload_len = 3u,
  };
  return H2_PAL_OK;
}

static void fake_rpc_cancel(h2_gizclaw_rpc_request_t* request) {
  assert(request == (h2_gizclaw_rpc_request_t*)s_env);
}

static void fake_rpc_destroy(h2_gizclaw_rpc_request_t* request) {
  assert(request == (h2_gizclaw_rpc_request_t*)s_env);
  h2_atomic_fetch_add_explicit(&s_env->rpc_destroy_count, 1u,
                               H2_ATOMIC_RELEASE);
}

static const h2_gizclaw_async_rpc_ops_t s_rpc_ops = {
    .start = fake_rpc_start,
    .result = fake_rpc_result,
    .cancel = fake_rpc_cancel,
    .destroy = fake_rpc_destroy,
};

static int fake_profile_start(h2_gizclaw_client_t* client,
                              h2_gizclaw_rpc_method_t method,
                              h2_gizclaw_rpc_bytes_t payload,
                              uint32_t timeout_ms,
                              h2_gizclaw_rpc_request_t** out_request) {
  assert(client == (h2_gizclaw_client_t*)s_env);
  assert(method == s_env->expected_method);
  assert(payload.len == s_env->expected_payload_len);
  if (payload.len != 0u)
    assert(memcmp(payload.data, s_env->expected_payload, payload.len) == 0);
  assert(timeout_ms == 1234u);
  *out_request = (h2_gizclaw_rpc_request_t*)s_env;
  h2_atomic_fetch_add_explicit(&s_env->rpc_start_count, 1u, H2_ATOMIC_RELEASE);
  return H2_PAL_OK;
}

static int fake_profile_result(h2_gizclaw_rpc_request_t* request,
                               h2_gizclaw_rpc_response_t* out_response) {
  assert(request == (h2_gizclaw_rpc_request_t*)s_env);
  h2_atomic_fetch_add_explicit(&s_env->rpc_result_count, 1u, H2_ATOMIC_RELEASE);
  if (!h2_atomic_load_explicit(&s_env->run_gate, H2_ATOMIC_ACQUIRE))
    return H2_PAL_ERR_WOULD_BLOCK;
  if (s_env->rpc_result != H2_PAL_OK) return s_env->rpc_result;
  const h2_pal_mem_api_t* allocator = s_env->service->client_config.allocator;
  uint8_t* payload = NULL;
  if (s_env->response_payload_len != 0u) {
    payload = h2_pal_mem_alloc(allocator, s_env->response_payload_len);
    assert(payload != NULL);
    memcpy(payload, s_env->response_payload, s_env->response_payload_len);
  }
  *out_response = (h2_gizclaw_rpc_response_t){
      .result_payload = payload,
      .result_payload_len = s_env->response_payload_len,
      .has_error = s_env->rpc_remote_error,
      .error_code = s_env->rpc_remote_error ? 400 : 0,
  };
  return H2_PAL_OK;
}

static const h2_gizclaw_async_rpc_ops_t s_profile_ops = {
    .start = fake_profile_start,
    .result = fake_profile_result,
    .cancel = fake_rpc_cancel,
    .destroy = fake_rpc_destroy,
};

static bool original_cancel_requested(void* user) {
  test_env_t* env = user;
  return h2_atomic_load_explicit(&env->original_cancel, H2_ATOMIC_ACQUIRE);
}

static void receive_event(void* user, const h2_gizclaw_client_event_t* event) {
  test_env_t* env = user;
  assert(pthread_equal(pthread_self(), env->app_thread));
  assert(event != NULL);
  assert(event->kind == H2_GIZCLAW_CLIENT_EVENT_WORKSPACE_HISTORY_UPDATED);
  assert(event->workspace_name.len == 9u);
  assert(memcmp(event->workspace_name.data, "workspace", 9u) == 0);
  assert(event->last_updated_at_unix_ms == 123u);
  h2_atomic_fetch_add_explicit(&env->event_callback_count, 1u,
                               H2_ATOMIC_RELEASE);
}

static h2_pal_result_t prepare_client(void* user,
                                      h2_gizclaw_cancel_fn cancel_requested,
                                      void* cancel_user) {
  test_env_t* env = user;
  assert(cancel_requested != NULL);
  (void)cancel_requested(cancel_user);
  h2_atomic_fetch_add_explicit(&env->prepare_count, 1u, H2_ATOMIC_RELAXED);
  return env->prepare_result;
}

static h2_pal_result_t run_immediate(
    void* user, h2_gizclaw_client_t* client,
    const h2_gizclaw_cancel_token_t* cancel_token) {
  test_env_t* env = user;
  assert(client == (h2_gizclaw_client_t*)env);
  assert(!h2_gizclaw_cancel_requested(cancel_token));
  h2_atomic_fetch_add_explicit(&env->run_count, 1u, H2_ATOMIC_RELAXED);
  return H2_PAL_OK;
}

static h2_pal_result_t run_until_released(
    void* user, h2_gizclaw_client_t* client,
    const h2_gizclaw_cancel_token_t* cancel_token) {
  test_env_t* env = user;
  assert(client == (h2_gizclaw_client_t*)env);
  h2_atomic_fetch_add_explicit(&env->run_count, 1u, H2_ATOMIC_RELAXED);
  while (!h2_atomic_load_explicit(&env->run_gate, H2_ATOMIC_ACQUIRE) &&
         !h2_gizclaw_cancel_requested(cancel_token)) {
    sched_yield();
  }
  const h2_pal_result_t result =
      h2_gizclaw_cancel_requested(cancel_token) ? H2_PAL_ERR_CLOSED : H2_PAL_OK;
  h2_atomic_fetch_add_explicit(&env->run_exit_count, 1u, H2_ATOMIC_RELEASE);
  return result;
}

static h2_pal_result_t run_io_failure(
    void* user, h2_gizclaw_client_t* client,
    const h2_gizclaw_cancel_token_t* cancel_token) {
  test_env_t* env = user;
  assert(client == (h2_gizclaw_client_t*)env);
  assert(!h2_gizclaw_cancel_requested(cancel_token));
  h2_atomic_fetch_add_explicit(&env->run_count, 1u, H2_ATOMIC_RELAXED);
  return H2_PAL_ERR_IO;
}

static h2_pal_result_t start_pending(
    void* user, h2_gizclaw_client_t* client,
    const h2_gizclaw_cancel_token_t* cancel_token) {
  test_env_t* env = user;
  assert(client == (h2_gizclaw_client_t*)env);
  assert(!h2_gizclaw_cancel_requested(cancel_token));
  h2_atomic_fetch_add_explicit(&env->async_start_count, 1u, H2_ATOMIC_RELEASE);
  return H2_PAL_ERR_WOULD_BLOCK;
}

static h2_pal_result_t poll_pending(
    void* user, h2_gizclaw_client_t* client,
    const h2_gizclaw_cancel_token_t* cancel_token) {
  test_env_t* env = user;
  assert(client == (h2_gizclaw_client_t*)env);
  if (h2_gizclaw_cancel_requested(cancel_token)) return H2_PAL_ERR_CLOSED;
  const unsigned count = h2_atomic_fetch_add_explicit(&env->async_poll_count,
                                                      1u, H2_ATOMIC_RELEASE) +
                         1u;
  return count >= 3u ? H2_PAL_OK : H2_PAL_ERR_WOULD_BLOCK;
}

static h2_pal_result_t run_transport_closed(
    void* user, h2_gizclaw_client_t* client,
    const h2_gizclaw_cancel_token_t* cancel_token) {
  test_env_t* env = user;
  assert(client == (h2_gizclaw_client_t*)env);
  assert(!h2_gizclaw_cancel_requested(cancel_token));
  h2_atomic_fetch_add_explicit(&env->run_count, 1u, H2_ATOMIC_RELAXED);
  return H2_PAL_ERR_CLOSED;
}

/* Exercise scheduler ordering via its real asynchronous admission path. */
static h2_pal_result_t submit_test_operation(
    h2_gizclaw_service_t* service, uint64_t identity,
    h2_gizclaw_operation_run_fn run,
    h2_gizclaw_operation_completion_fn completion, void* user,
    h2_gizclaw_operation_t** out_operation) {
  return h2_gizclaw_service_submit_async_internal(
      service, identity, run, run, completion, user, out_operation);
}

static void record_completion(void* user, h2_gizclaw_operation_t* operation,
                              const h2_gizclaw_operation_result_t* result) {
  test_env_t* env = user;
  assert(pthread_equal(pthread_self(), env->app_thread));
  assert(&operation->result == result);
  const size_t index =
      h2_atomic_load_explicit(&env->completion_count, H2_ATOMIC_RELAXED);
  assert(index < 8u);
  env->completed[index] = result->identity;
  env->terminal_kinds[index] = result->terminal_kind;
  env->completion_results[index] = result->result;
  h2_atomic_store_explicit(&env->completion_count, index + 1u,
                           H2_ATOMIC_RELEASE);
  if (env->release_in_completion) h2_gizclaw_operation_release(operation);
}

static void record_req_completion(void* user, h2_gizclaw_req_t* request,
                                  const h2_gizclaw_operation_result_t* result) {
  test_env_t* env = user;
  assert(pthread_equal(pthread_self(), env->app_thread));
  assert(request != NULL && result != NULL);
  const size_t index =
      h2_atomic_load_explicit(&env->completion_count, H2_ATOMIC_RELAXED);
  assert(index < 8u);
  env->completed[index] = result->identity;
  env->terminal_kinds[index] = result->terminal_kind;
  env->completion_results[index] = result->result;
  h2_atomic_store_explicit(&env->completion_count, index + 1u,
                           H2_ATOMIC_RELEASE);
  if (env->release_in_completion) h2_gizclaw_req_release(request);
}

static void ignore_notification(void* user) { (void)user; }

static void submit_and_cancel_from_completion(
    void* user, h2_gizclaw_operation_t* operation,
    const h2_gizclaw_operation_result_t* result) {
  test_env_t* env = user;
  assert(result->identity == 40u);
  assert(result->terminal_kind == H2_GIZCLAW_OPERATION_FINISHED);
  record_completion(user, operation, result);
  h2_gizclaw_operation_t* blocker = NULL;
  assert(submit_test_operation(env->service, 42u, run_until_released,
                               record_completion, env, &blocker) == H2_PAL_OK);
  h2_gizclaw_operation_t* next = NULL;
  assert(submit_test_operation(env->service, 41u, run_immediate,
                               record_completion, env, &next) == H2_PAL_OK);
  assert(h2_gizclaw_operation_cancel(next) == H2_PAL_OK);
  assert(h2_gizclaw_operation_cancel(next) == H2_PAL_OK);
  h2_atomic_store_explicit(&env->run_gate, true, H2_ATOMIC_RELEASE);
}

static void record_terminal(void* user, h2_pal_result_t result) {
  test_env_t* env = user;
  assert(pthread_equal(pthread_self(), env->app_thread));
  h2_atomic_fetch_add_explicit(&env->terminal_count, 1u, H2_ATOMIC_RELEASE);
  env->terminal_result = result;
}

static void wait_for_count_at(h2_atomic_uint_t* value, unsigned expected,
                              const char* function, int line) {
  uint64_t started = 0u, now = 0u;
  assert(h2_pal_time_get_monotonic_ms(h2_desktop_platform_time_api(),
                                      &started) == H2_PAL_OK);
  do {
    if (h2_atomic_load_explicit(value, H2_ATOMIC_ACQUIRE) >= expected) return;
    assert(h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u) ==
           H2_PAL_OK);
    assert(h2_pal_time_get_monotonic_ms(h2_desktop_platform_time_api(), &now) ==
           H2_PAL_OK);
  } while (now - started < 5000u);
  fprintf(stderr, "%s:%d: worker count=%u expected=%u\n", function, line,
          h2_atomic_load(value), expected);
  assert(false && "worker did not make progress");
}

#define wait_for_count(value, expected) \
  wait_for_count_at((value), (expected), __func__, __LINE__)

static void wait_until(test_env_t* env, size_t completion_count,
                       unsigned terminal_count,
                       unsigned progress_callback_count) {
  for (unsigned spin = 0u; spin < 1000000u; ++spin) {
    size_t dispatched = 0u;
    assert(h2_gizclaw_service_poll(env->service, 8u, &dispatched) == H2_PAL_OK);
    if (h2_atomic_load_explicit(&env->completion_count, H2_ATOMIC_ACQUIRE) >=
            completion_count &&
        h2_atomic_load_explicit(&env->terminal_count, H2_ATOMIC_ACQUIRE) >=
            terminal_count &&
        h2_atomic_load_explicit(&env->progress_callback_count,
                                H2_ATOMIC_ACQUIRE) >= progress_callback_count) {
      return;
    }
    sched_yield();
  }
  assert(false && "caller did not dispatch callback");
}

static const char s_wait_rpc_tag;

static void* run_sync_rpc(void* user) {
  test_env_t* env = user;
  env->sync_rpc_result = h2_gizclaw_req_create_rpc_internal(
      env->service, 70u, H2_GIZCLAW_RPC_SERVER_WORKFLOW_GET, &s_wait_rpc_tag,
      (h2_gizclaw_rpc_bytes_t){.data = (const uint8_t*)"req", .len = 3u}, 1234u,
      &env->sync_rpc);
  if (env->sync_rpc_result == H2_PAL_OK)
    env->sync_rpc_result = h2_gizclaw_req_do(env->sync_rpc, env, NULL, NULL,
                                             record_req_completion);
  if (env->sync_rpc_result == H2_PAL_OK)
    env->sync_rpc_result = h2_gizclaw_req_wait(env->sync_rpc, 5000u);
  h2_atomic_store_explicit(&env->sync_rpc_returned, true, H2_ATOMIC_RELEASE);
  return NULL;
}

/* The test thread is the App: dispatch here until the request reports its own
 * result. Requests that never finish fail the test after the bounded spin. */
static h2_pal_result_t app_wait_request(h2_gizclaw_service_t* service,
                                        h2_gizclaw_req_t* request) {
  for (unsigned spin = 0u; spin < 20000u; ++spin) {
    size_t dispatched = 0u;
    h2_pal_result_t rc = h2_gizclaw_service_poll(service, 1u, &dispatched);
    if (rc != H2_PAL_OK) return rc;
    rc = h2_gizclaw_req_wait(request, 1u);
    if (rc != H2_PAL_ERR_TIMEOUT) return rc;
  }
  return H2_PAL_ERR_TIMEOUT;
}

/* The test thread is the App. Run a synchronous helper on a job thread and
 * keep dispatching here until it returns, the way H106 calls them. */
typedef struct app_sync_call {
  h2_pal_result_t (*fn)(void* ctx);
  void* ctx;
  h2_pal_result_t result;
  h2_atomic_bool_t returned;
} app_sync_call_t;

static void* app_sync_entry(void* user) {
  app_sync_call_t* call = user;
  call->result = call->fn(call->ctx);
  h2_atomic_store_explicit(&call->returned, true, H2_ATOMIC_RELEASE);
  return NULL;
}

static h2_pal_result_t app_call_sync(h2_gizclaw_service_t* service,
                                     h2_pal_result_t (*fn)(void* ctx),
                                     void* ctx) {
  app_sync_call_t call = {.fn = fn, .ctx = ctx};
  h2_atomic_init(&call.returned, false);
  pthread_t job;
  assert(pthread_create(&job, NULL, app_sync_entry, &call) == 0);
  while (!h2_atomic_load_explicit(&call.returned, H2_ATOMIC_ACQUIRE)) {
    size_t dispatched = 0u;
    assert(h2_gizclaw_service_poll(service, 8u, &dispatched) == H2_PAL_OK);
    if (dispatched == 0u) sched_yield();
  }
  assert(pthread_join(job, NULL) == 0);
  return call.result;
}

static int fail_task_start(void* user, const h2_pal_task_options_t* options,
                           h2_pal_task_entry_t entry, void* ctx,
                           h2_pal_task_t** out_task) {
  (void)user;
  assert(options != NULL);
  assert(strcmp(options->name, h2_gizclaw_net_task_name) == 0);
  (void)entry;
  (void)ctx;
  *out_task = NULL;
  return H2_PAL_ERR_TASK;
}

static const h2_pal_task_vtable_t s_fail_task_vtable = {
    .start = fail_task_start,
};

static const h2_pal_task_api_t s_fail_task_api = {
    .vtable = &s_fail_task_vtable,
};

static h2_gizclaw_service_t* create_service(test_env_t* env, size_t capacity) {
  memset(env, 0, sizeof(*env));
  env->connect_result = H2_PAL_OK;
  env->poll_result = H2_PAL_ERR_TIMEOUT;
  env->event_dispatch_result = H2_PAL_ERR_WOULD_BLOCK;
  env->prepare_result = H2_PAL_OK;
  env->progress_result = H2_PAL_OK;
  env->release_in_completion = true;
  env->app_thread = pthread_self();
  assert(h2_atomic_uint_init(&env->init_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->connect_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->poll_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->event_handler_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->event_dispatch_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->event_callback_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->close_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->deinit_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->cleanup_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->run_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->run_exit_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->async_start_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->async_poll_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->rpc_start_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->rpc_result_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->rpc_destroy_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->prepare_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->progress_call_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->progress_callback_count, 0u) ==
         H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->progress_exit_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&env->run_gate, false) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&env->connect_gate, true) == H2_ATOMIC_OK);
  assert(h2_atomic_ptr_init(&env->closed_queue, NULL) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&env->event_dispatch_gate, true) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&env->event_emitted, false) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&env->original_cancel, false) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&env->disconnect, false) == H2_ATOMIC_OK);
  assert(h2_atomic_size_init(&env->completion_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->terminal_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&env->sync_rpc_returned, false) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&env->rpc_callback_count, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_size_init(&env->clock_ms, 0u) == H2_ATOMIC_OK);
  s_env = env;
  h2_gizclaw_service_test_set_client_ops(&s_client_ops);
  /* The test thread is the App: it owns dispatch through service_poll(), and
   * the Service signals dispatch work through the (fake) Runtime. */
  h2_gizclaw_service_test_set_runtime_notify(fake_runtime_notify);

  static h2_gizclaw_config_t client_config;
  memset(&client_config, 0, sizeof(client_config));
  client_config.allocator = h2_desktop_platform_default_allocator();
  client_config.time = h2_desktop_platform_time_api();
  client_config.cancel_requested = original_cancel_requested;
  client_config.cancel_user = env;
  h2_gizclaw_service_config_t config = {
      .client_config = &client_config,
      .task = h2_desktop_platform_task_api(),
      .queue = &s_queue_api,
      .sync = h2_desktop_platform_sync_api(),
      .runtime = (h2_runtime_t*)env,
      .net_task_options = {.name = "gizclaw-net-test", .min_stack_size = 0u},
      .operation_capacity = capacity,
      .client_poll_timeout_ms = 1,
      .on_event = receive_event,
      .event_user = env,
      .prepare = prepare_client,
      .prepare_user = env,
      .cleanup = cleanup_client,
      .cleanup_user = env,
      .terminal = record_terminal,
      .terminal_user = env,
  };
  h2_gizclaw_service_t* service = NULL;
  assert(h2_gizclaw_service_init(&config, &service) == H2_PAL_OK);
  assert(service != NULL);
  env->service = service;
  return service;
}

static void test_fifo_capacity_and_dispatch(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 2u);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_start(service) == H2_PAL_ERR_INVALID_STATE);

  h2_gizclaw_operation_t* first = NULL;
  h2_gizclaw_operation_t* second = NULL;
  h2_gizclaw_operation_t* rejected = NULL;
  assert(submit_test_operation(service, 1u, run_immediate, record_completion,
                               &env, &first) == H2_PAL_OK);
  assert(submit_test_operation(service, 2u, run_immediate, record_completion,
                               &env, &second) == H2_PAL_OK);
  assert(submit_test_operation(service, 3u, run_immediate, record_completion,
                               &env, &rejected) == H2_PAL_ERR_WOULD_BLOCK);
  assert(rejected == NULL);
  wait_for_count(&env.run_count, 2u);
  assert(h2_atomic_load_explicit(&env.event_handler_count, H2_ATOMIC_ACQUIRE) ==
         1u);
  assert(h2_atomic_load_explicit(&env.event_dispatch_count, H2_ATOMIC_ACQUIRE) >
         0u);
  wait_until(&env, 2u, 0u, 0u);
  assert(h2_atomic_load_explicit(&env.event_callback_count,
                                 H2_ATOMIC_ACQUIRE) == 1u);
  assert(env.completed[0] == 1u);
  assert(env.completed[1] == 2u);

  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_atomic_load(&env.close_count) == 1u);
  assert(h2_atomic_load(&env.deinit_count) == 1u);
  assert(h2_atomic_load(&env.cleanup_count) == 1u);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

/* Every piece of dispatch work wakes the Runtime; the Runtime, not the
 * service, coalesces those wakes, and a poll whose budget leaves work pending
 * wakes it once more. */
static void test_runtime_dispatch_notifies_runtime(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 2u);
  service->config.runtime = (h2_runtime_t*)&env;
  service->config.on_event = NULL;
  h2_atomic_store_explicit(&s_runtime_notify_count, 0u, H2_ATOMIC_RELAXED);
  h2_gizclaw_service_test_set_runtime_notify(fake_runtime_notify);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);

  h2_gizclaw_operation_t* first = NULL;
  h2_gizclaw_operation_t* second = NULL;
  assert(submit_test_operation(service, 101u, run_immediate, record_completion,
                               &env, &first) == H2_PAL_OK);
  assert(submit_test_operation(service, 102u, run_immediate, record_completion,
                               &env, &second) == H2_PAL_OK);
  bool both_ready = false;
  for (size_t attempt = 0u; attempt < 1000000u; ++attempt) {
    assert(h2_pal_mutex_lock(service->config.sync, service->mutex) ==
           H2_PAL_OK);
    const size_t ready = service->dispatch_item_count;
    assert(h2_pal_mutex_unlock(service->config.sync, service->mutex) ==
           H2_PAL_OK);
    if (ready >= 2u) {
      both_ready = true;
      break;
    }
    sched_yield();
  }
  assert(both_ready);
  assert(h2_atomic_load_explicit(&s_runtime_notify_count, H2_ATOMIC_ACQUIRE) ==
         2u);

  size_t dispatched = 0u;
  assert(h2_gizclaw_service_poll(service, 1u, &dispatched) == H2_PAL_OK);
  assert(dispatched == 1u);
  assert(h2_atomic_load_explicit(&s_runtime_notify_count, H2_ATOMIC_ACQUIRE) ==
         3u);
  assert(h2_gizclaw_service_poll(service, 2u, &dispatched) == H2_PAL_OK);
  assert(dispatched == 1u);
  assert(h2_atomic_load_explicit(&s_runtime_notify_count, H2_ATOMIC_ACQUIRE) ==
         3u);
  assert(h2_atomic_load_explicit(&env.completion_count, H2_ATOMIC_ACQUIRE) ==
         2u);

  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_service_test_set_runtime_notify(NULL);
}

static void test_pending_operation_does_not_block_following_work(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 2u);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);

  h2_gizclaw_operation_t* pending = NULL;
  assert(h2_gizclaw_service_submit_async_internal(
             service, 4u, start_pending, poll_pending, record_completion, &env,
             &pending) == H2_PAL_OK);
  wait_for_count(&env.async_start_count, 1u);

  h2_gizclaw_operation_t* immediate = NULL;
  assert(submit_test_operation(service, 5u, run_immediate, record_completion,
                               &env, &immediate) == H2_PAL_OK);
  wait_for_count(&env.run_count, 1u);
  wait_for_count(&env.async_poll_count, 3u);
  wait_until(&env, 2u, 0u, 0u);
  assert(env.terminal_kinds[0] == H2_GIZCLAW_OPERATION_FINISHED);
  assert(env.terminal_kinds[1] == H2_GIZCLAW_OPERATION_FINISHED);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_queued_cancel_and_stop_drain(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 3u);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_operation_t* first = NULL;
  h2_gizclaw_operation_t* second = NULL;
  assert(submit_test_operation(service, 10u, run_until_released,
                               record_completion, &env, &first) == H2_PAL_OK);
  assert(submit_test_operation(service, 11u, run_immediate, record_completion,
                               &env, &second) == H2_PAL_OK);
  wait_for_count(&env.run_count, 1u);
  assert(h2_gizclaw_operation_cancel(second) == H2_PAL_OK);
  h2_atomic_store_explicit(&env.run_gate, true, H2_ATOMIC_RELEASE);
  wait_for_count(&env.run_count, 1u);
  wait_until(&env, 2u, 0u, 0u);
  assert(env.terminal_kinds[0] == H2_GIZCLAW_OPERATION_FINISHED);
  assert(env.terminal_kinds[1] == H2_GIZCLAW_OPERATION_CANCELED);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_stop_cancels_running_without_inline_callback(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 1u);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_operation_t* operation = NULL;
  assert(submit_test_operation(service, 20u, run_until_released,
                               record_completion, &env,
                               &operation) == H2_PAL_OK);
  wait_for_count(&env.run_count, 1u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  wait_until(&env, 1u, 0u, 0u);
  assert(h2_atomic_load_explicit(&env.completion_count, H2_ATOMIC_ACQUIRE) ==
         1u);
  assert(env.terminal_kinds[0] == H2_GIZCLAW_OPERATION_SERVICE_CLOSED);
  assert(h2_atomic_load_explicit(&env.terminal_count, H2_ATOMIC_ACQUIRE) == 0u);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_connect_failure_is_terminal(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 1u);
  env.connect_result = H2_PAL_ERR_IO;
  h2_atomic_store_explicit(&env.connect_gate, false, H2_ATOMIC_RELEASE);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_operation_t* operation = NULL;
  assert(submit_test_operation(service, 30u, run_immediate, record_completion,
                               &env, &operation) == H2_PAL_OK);
  h2_atomic_store_explicit(&env.connect_gate, true, H2_ATOMIC_RELEASE);
  wait_for_count(&env.connect_count, 1u);
  wait_until(&env, 1u, 1u, 0u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(env.terminal_kinds[0] == H2_GIZCLAW_OPERATION_SERVICE_CLOSED);
  assert(h2_atomic_load_explicit(&env.terminal_count, H2_ATOMIC_ACQUIRE) == 1u);
  assert(env.terminal_result == H2_PAL_ERR_IO);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

typedef struct queued_stop_waiter {
  h2_gizclaw_req_t* request;
  h2_pal_semaphore_t* accepted;
  h2_pal_semaphore_t* done;
  h2_pal_result_t result;
} queued_stop_waiter_t;

static void* wait_queued_stop(void* user) {
  queued_stop_waiter_t* waiter = user;
  const h2_pal_sync_api_t* sync = h2_desktop_platform_sync_api();
  assert(h2_gizclaw_req_do(waiter->request, NULL, NULL, NULL, NULL) ==
         H2_PAL_OK);
  assert(h2_pal_semaphore_give(sync, waiter->accepted) == H2_PAL_OK);
  /* A missing completion must fail, never hang the test runner. */
  waiter->result = h2_gizclaw_req_wait(waiter->request, 5000u);
  assert(h2_pal_semaphore_give(sync, waiter->done) == H2_PAL_OK);
  return NULL;
}

static void test_stop_during_connect_settles_queued_request(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 2u);
  /* Model PAL providers that refuse even buffered receives after close. */
  env.reject_closed_receives = true;
  h2_atomic_store(&env.connect_gate, false);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  wait_for_count(&env.connect_count, 1u);
  queued_stop_waiter_t waiter = {0};
  h2_gizclaw_req_t* late = NULL;
  assert(h2_gizclaw_req_create_ping(service, 1u, 45000u, &waiter.request) ==
         H2_PAL_OK);
  assert(h2_gizclaw_req_create_ping(service, 2u, 45000u, &late) == H2_PAL_OK);
  const h2_pal_sync_api_t* sync = h2_desktop_platform_sync_api();
  const h2_pal_semaphore_config_t config = {.max_count = 1u};
  assert(h2_pal_semaphore_create(sync, &config, &waiter.accepted) == H2_PAL_OK);
  assert(h2_pal_semaphore_create(sync, &config, &waiter.done) == H2_PAL_OK);
  pthread_t thread;
  assert(pthread_create(&thread, NULL, wait_queued_stop, &waiter) == 0);
  assert(h2_pal_semaphore_take(sync, waiter.accepted, 5000u) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_pal_semaphore_take(sync, waiter.done, 6000u) == H2_PAL_OK);
  assert(pthread_join(thread, NULL) == 0);
  assert(waiter.result == H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_req_wait(waiter.request, 0u) == H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_req_do(waiter.request, NULL, NULL, NULL, NULL) ==
         H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_req_do(late, NULL, NULL, NULL, NULL) == H2_PAL_ERR_CLOSED);
  assert(h2_atomic_load(&env.rpc_start_count) == 0u);
  h2_gizclaw_req_release(late);
  h2_gizclaw_req_release(waiter.request);
  assert(h2_pal_semaphore_destroy(sync, waiter.accepted) == H2_PAL_OK);
  assert(h2_pal_semaphore_destroy(sync, waiter.done) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_req_do_after_stop_before_start(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 1u);
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_ping(service, 1u, 45000u, &request) ==
         H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) ==
         H2_PAL_ERR_CLOSED);
  h2_gizclaw_req_release(request);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_event_dispatch_failure_is_terminal(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 1u);
  env.event_dispatch_result = H2_PAL_ERR_IO;
  h2_atomic_store_explicit(&env.event_dispatch_gate, false, H2_ATOMIC_RELEASE);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  wait_for_count(&env.event_dispatch_count, 1u);

  h2_gizclaw_operation_t* operation = NULL;
  assert(submit_test_operation(service, 33u, run_immediate, record_completion,
                               &env, &operation) == H2_PAL_OK);
  h2_atomic_store_explicit(&env.event_dispatch_gate, true, H2_ATOMIC_RELEASE);

  wait_for_count(&env.cleanup_count, 1u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_atomic_load_explicit(&env.run_count, H2_ATOMIC_ACQUIRE) == 0u);
  assert(h2_atomic_load_explicit(&env.close_count, H2_ATOMIC_ACQUIRE) == 1u);
  assert(h2_atomic_load_explicit(&env.deinit_count, H2_ATOMIC_ACQUIRE) == 1u);
  assert(h2_atomic_load_explicit(&env.cleanup_count, H2_ATOMIC_ACQUIRE) == 1u);

  wait_until(&env, 1u, 1u, 0u);
  assert(env.terminal_kinds[0] == H2_GIZCLAW_OPERATION_SERVICE_CLOSED);
  assert(env.completion_results[0] == H2_PAL_ERR_CLOSED);
  assert(h2_atomic_load_explicit(&env.terminal_count, H2_ATOMIC_ACQUIRE) == 1u);
  assert(env.terminal_result == H2_PAL_ERR_IO);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_operation_error_and_transport_closed(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 2u);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_operation_t* operation = NULL;
  assert(submit_test_operation(service, 31u, run_io_failure, record_completion,
                               &env, &operation) == H2_PAL_OK);
  wait_for_count(&env.run_count, 1u);
  wait_until(&env, 1u, 0u, 0u);
  assert(env.terminal_kinds[0] == H2_GIZCLAW_OPERATION_FINISHED);
  assert(env.completion_results[0] == H2_PAL_ERR_IO);
  assert(h2_atomic_load_explicit(&env.terminal_count, H2_ATOMIC_ACQUIRE) == 0u);

  operation = NULL;
  assert(submit_test_operation(service, 32u, run_transport_closed,
                               record_completion, &env,
                               &operation) == H2_PAL_OK);
  wait_for_count(&env.run_count, 2u);
  wait_until(&env, 2u, 0u, 0u);
  assert(env.terminal_kinds[1] == H2_GIZCLAW_OPERATION_FINISHED);
  assert(env.completion_results[1] == H2_PAL_ERR_CLOSED);
  assert(h2_atomic_load_explicit(&env.terminal_count, H2_ATOMIC_ACQUIRE) == 0u);
  assert(submit_test_operation(service, 34u, run_immediate, record_completion,
                               &env, &operation) == H2_PAL_OK);
  wait_until(&env, 3u, 0u, 0u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_running_cancel_is_idempotent_and_late_safe(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 1u);
  env.release_in_completion = false;
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_operation_t* operation = NULL;
  assert(submit_test_operation(service, 35u, run_until_released,
                               record_completion, &env,
                               &operation) == H2_PAL_OK);
  wait_for_count(&env.run_count, 1u);
  assert(h2_gizclaw_operation_cancel(operation) == H2_PAL_OK);
  assert(h2_gizclaw_operation_cancel(operation) == H2_PAL_OK);
  wait_for_count(&env.run_exit_count, 1u);
  assert(h2_gizclaw_operation_cancel(operation) == H2_PAL_OK);
  wait_until(&env, 1u, 0u, 0u);
  assert(env.terminal_kinds[0] == H2_GIZCLAW_OPERATION_CANCELED);
  h2_gizclaw_operation_release(operation);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_callback_can_submit_cancel_and_release(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 3u);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_operation_t* first = NULL;
  assert(submit_test_operation(service, 40u, run_immediate,
                               submit_and_cancel_from_completion, &env,
                               &first) == H2_PAL_OK);
  wait_for_count(&env.run_count, 1u);
  wait_until(&env, 3u, 0u, 0u);
  assert(env.completed[1] == 42u);
  assert(env.terminal_kinds[1] == H2_GIZCLAW_OPERATION_FINISHED);
  assert(env.completed[2] == 41u);
  assert(env.terminal_kinds[2] == H2_GIZCLAW_OPERATION_CANCELED);
  assert(h2_atomic_load(&env.run_count) == 2u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_prepare_init_and_poll_failures_are_terminal(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 1u);
  env.prepare_result = H2_PAL_ERR_IO;
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  wait_for_count(&env.prepare_count, 1u);
  wait_until(&env, 0u, 1u, 0u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_atomic_load_explicit(&env.terminal_count, H2_ATOMIC_ACQUIRE) == 1u);
  assert(env.terminal_result == H2_PAL_ERR_IO);
  assert(h2_atomic_load(&env.init_count) == 0u);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);

  service = create_service(&env, 1u);
  env.init_result = H2_PAL_ERR_NO_MEMORY;
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  wait_for_count(&env.init_count, 1u);
  wait_until(&env, 0u, 1u, 0u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_atomic_load_explicit(&env.terminal_count, H2_ATOMIC_ACQUIRE) == 1u);
  assert(env.terminal_result == H2_PAL_ERR_NO_MEMORY);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);

  service = create_service(&env, 1u);
  env.poll_result = H2_PAL_ERR_IO;
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  wait_for_count(&env.poll_count, 1u);
  wait_until(&env, 0u, 1u, 0u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_atomic_load_explicit(&env.terminal_count, H2_ATOMIC_ACQUIRE) == 1u);
  assert(env.terminal_result == H2_PAL_ERR_IO);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_original_cancel_and_unstarted_lifecycle(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 1u);
  h2_gizclaw_operation_t* operation = NULL;
  assert(submit_test_operation(service, 50u, run_immediate, record_completion,
                               &env, &operation) == H2_PAL_ERR_INVALID_STATE);
  assert(operation == NULL);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_start(service) == H2_PAL_ERR_INVALID_STATE);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);

  service = create_service(&env, 1u);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_atomic_store_explicit(&env.original_cancel, true, H2_ATOMIC_RELEASE);
  assert(submit_test_operation(service, 51u, run_until_released,
                               record_completion, &env,
                               &operation) == H2_PAL_OK);
  wait_for_count(&env.run_count, 1u);
  wait_for_count(&env.run_exit_count, 1u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  wait_until(&env, 1u, 1u, 0u);
  assert(h2_atomic_load_explicit(&env.completion_count, H2_ATOMIC_ACQUIRE) ==
         1u);
  assert(h2_atomic_load_explicit(&env.terminal_count, H2_ATOMIC_ACQUIRE) == 1u);
  assert(env.terminal_result == H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_task_start_failure_can_deinit(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 1u);
  service->config.task = &s_fail_task_api;
  assert(h2_gizclaw_service_start(service) == H2_PAL_ERR_TASK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_req_wait_does_not_require_callback_dispatch(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 1u);
  env.release_in_completion = false;
  h2_gizclaw_async_rpc_test_set_ops(&s_rpc_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  pthread_t waiter;
  assert(pthread_create(&waiter, NULL, run_sync_rpc, &env) == 0);
  assert(pthread_join(waiter, NULL) == 0);
  assert(env.sync_rpc_result == H2_PAL_OK);
  assert(h2_atomic_load(&env.completion_count) == 0u);
  const h2_gizclaw_rpc_response_t* response = NULL;
  assert(h2_gizclaw_req_response_internal(env.sync_rpc, &s_wait_rpc_tag,
                                          &response) == H2_PAL_OK);
  assert(response != NULL && response->result_payload_len == 3u);
  assert(memcmp(response->result_payload, "rsp", 3u) == 0);
  assert(h2_atomic_load(&env.rpc_destroy_count) == 1u);
  assert(h2_gizclaw_req_wait(env.sync_rpc, 0u) == H2_PAL_OK);
  for (unsigned spin = 0u;
       spin < 1000000u && h2_atomic_load(&env.completion_count) == 0u; ++spin) {
    size_t dispatched = 0u;
    assert(h2_gizclaw_service_poll(service, 1u, &dispatched) == H2_PAL_OK);
    if (dispatched == 0u) sched_yield();
  }
  assert(h2_atomic_load(&env.completion_count) == 1u);
  h2_gizclaw_req_release(env.sync_rpc);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_async_rpc_test_set_ops(NULL);
}

static h2_gizclaw_service_t* create_profile_service(test_env_t* env) {
  static const uint8_t response[] = {0x0a, 3, 0x12, 1, 'A'};
  h2_gizclaw_service_t* service = create_service(env, 4u);
  h2_atomic_store(&env->event_emitted, true);
  env->expected_method = H2_GIZCLAW_RPC_SERVER_INFO_GET;
  env->response_payload = response;
  env->response_payload_len = sizeof(response);
  h2_atomic_store(&env->run_gate, true);
  h2_gizclaw_async_rpc_test_set_ops(&s_profile_ops);
  return service;
}

static void test_debug_get_request_paths(void) {
  /* Wire: ServerGetRuntimeResponse.value (field 1) wrapping
   * Runtime.debug_mode (field 6). */
  const char* modes[] = {"off", "readonly", "fullcontrol", "future-mode"};
  for (unsigned scenario = 0; scenario < 8; ++scenario) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    const char* mode = modes[scenario < 4 ? scenario : 1];
    const size_t len = strlen(mode);
    uint8_t wire[72] = {0x0a, (uint8_t)(len + 2), 0x32, (uint8_t)len};
    memcpy(wire + 4, mode, len);
    /* scenario 4: value present, no debug_mode stored yet -> empty mode. */
    const uint8_t no_mode_wire[] = {0x0a, 0x00};
    env.expected_method = H2_GIZCLAW_RPC_SERVER_RUNTIME_GET;
    env.expected_payload = NULL;
    env.expected_payload_len = 0;
    env.response_payload = scenario == 4 ? no_mode_wire : wire;
    env.response_payload_len = scenario == 4   ? sizeof(no_mode_wire)
                               : scenario == 5 ? 0
                                               : len + 4;
    env.rpc_remote_error = scenario == 6;
    env.rpc_result = scenario == 7 ? H2_PAL_ERR_TIMEOUT : H2_PAL_OK;
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_debug_get(service, 1, 1234, &request) ==
           H2_PAL_OK);
    h2_gizclaw_debug_state_t state;
    assert(h2_gizclaw_resp_parse_debug_get(request, &state) ==
           H2_PAL_ERR_INVALID_STATE);
    assert(state.mode[0] == '\0');
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    int execution = scenario == 6 ? H2_GIZCLAW_ERR_REMOTE : env.rpc_result;
    assert(h2_gizclaw_req_wait(request, 2000) == execution);
    /* A get response never parses as a set response. */
    assert(h2_gizclaw_resp_parse_debug_set(request, &state) ==
           H2_PAL_ERR_INVALID_ARG);
    int result = scenario == 5 ? H2_PAL_ERR_FORMAT : execution;
    assert(h2_gizclaw_resp_parse_debug_get(request, &state) == result);
    if (result == H2_PAL_OK && scenario != 4)
      assert(strcmp(state.mode, mode) == 0);
    else
      assert(state.mode[0] == '\0');
    h2_gizclaw_req_release(request);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

/* Dispatch on the App thread until the library's debug request settles. */
static h2_gizclaw_debug_snapshot_t debug_settle(h2_gizclaw_service_t* service) {
  h2_gizclaw_debug_snapshot_t snapshot;
  for (unsigned spin = 0u; spin < 20000u; ++spin) {
    assert(h2_gizclaw_debug_snapshot(service, &snapshot) == H2_PAL_OK);
    if (!snapshot.busy) return snapshot;
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
  }
  assert(false);
  return snapshot;
}

static void test_debug_state_paths(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_gizclaw_debug_snapshot_t snapshot;
  assert(h2_gizclaw_debug_snapshot(NULL, &snapshot) == H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_debug_snapshot(service, &snapshot) == H2_PAL_OK);
  assert(!snapshot.known && !snapshot.busy && snapshot.revision == 0u);

  /* Refresh reads server.runtime.get and adopts the confirmed mode. */
  const uint8_t get_wire[] = {0x0a, 0x0a, 0x32, 0x08, 'r', 'e',
                              'a',  'd',  'o',  'n',  'l', 'y'};
  env.expected_method = H2_GIZCLAW_RPC_SERVER_RUNTIME_GET;
  env.expected_payload = NULL;
  env.expected_payload_len = 0;
  env.response_payload = get_wire;
  env.response_payload_len = sizeof(get_wire);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  /* Hold the fake RPC open: one request in flight makes the library busy. */
  h2_atomic_store(&env.run_gate, false);
  assert(h2_gizclaw_debug_refresh(service, 1234) == H2_PAL_OK);
  assert(h2_gizclaw_debug_snapshot(service, &snapshot) == H2_PAL_OK);
  assert(snapshot.busy && !snapshot.known);
  assert(h2_gizclaw_debug_refresh(service, 1234) == H2_PAL_ERR_BUSY);
  h2_atomic_store(&env.run_gate, true);
  snapshot = debug_settle(service);
  assert(snapshot.known && !strcmp(snapshot.mode, "readonly") &&
         snapshot.last_result == H2_PAL_OK && snapshot.revision == 1u);

  /* A server without a stored mode is known with an empty mode. */
  const uint8_t no_mode_wire[] = {0x0a, 0x00};
  env.response_payload = no_mode_wire;
  env.response_payload_len = sizeof(no_mode_wire);
  assert(h2_gizclaw_debug_refresh(service, 1234) == H2_PAL_OK);
  snapshot = debug_settle(service);
  assert(snapshot.known && snapshot.mode[0] == '\0' && snapshot.revision == 2u);

  /* Set adopts the mode only from the server's confirmation. */
  const uint8_t put_wire[] = {0x0a, 0x03, 'o', 'f', 'f'};
  env.expected_method = H2_GIZCLAW_RPC_SERVER_RUNTIME_PUT;
  env.expected_payload = put_wire;
  env.expected_payload_len = sizeof(put_wire);
  env.response_payload = put_wire;
  env.response_payload_len = sizeof(put_wire);
  h2_atomic_store(&env.run_gate, false);
  assert(h2_gizclaw_debug_set_mode(service, (h2_gizclaw_str_t){"off", 3},
                                   1234) == H2_PAL_OK);
  assert(h2_gizclaw_debug_set_mode(service, (h2_gizclaw_str_t){"off", 3},
                                   1234) == H2_PAL_ERR_BUSY);
  /* The snapshot keeps the last confirmed mode until the server answers. */
  assert(h2_gizclaw_debug_snapshot(service, &snapshot) == H2_PAL_OK);
  assert(snapshot.busy && snapshot.mode[0] == '\0');
  h2_atomic_store(&env.run_gate, true);
  snapshot = debug_settle(service);
  assert(snapshot.known && !strcmp(snapshot.mode, "off") &&
         snapshot.revision == 3u);

  /* A remote failure keeps the last confirmed mode and reports the error. */
  const uint8_t full_wire[] = {0x0a, 0x0b, 'f', 'u', 'l', 'l', 'c',
                               'o',  'n',  't', 'r', 'o', 'l'};
  env.expected_payload = full_wire;
  env.expected_payload_len = sizeof(full_wire);
  env.rpc_remote_error = true;
  assert(h2_gizclaw_debug_set_mode(service,
                                   (h2_gizclaw_str_t){"fullcontrol", 11},
                                   1234) == H2_PAL_OK);
  snapshot = debug_settle(service);
  assert(snapshot.known && !strcmp(snapshot.mode, "off") &&
         snapshot.last_result == H2_GIZCLAW_ERR_REMOTE &&
         snapshot.revision == 4u);
  env.rpc_remote_error = false;

  /* A terminal execution timeout is folded as a failure, never left busy. */
  env.expected_method = H2_GIZCLAW_RPC_SERVER_RUNTIME_GET;
  env.expected_payload = NULL;
  env.expected_payload_len = 0;
  env.rpc_result = H2_PAL_ERR_TIMEOUT;
  assert(h2_gizclaw_debug_refresh(service, 1234) == H2_PAL_OK);
  snapshot = debug_settle(service);
  assert(!snapshot.busy && snapshot.last_result == H2_PAL_ERR_TIMEOUT &&
         !strcmp(snapshot.mode, "off") && snapshot.revision == 5u);
  assert(h2_gizclaw_debug_refresh(service, 1234) == H2_PAL_OK);
  env.rpc_result = H2_PAL_OK;
  snapshot = debug_settle(service);
  assert(!snapshot.busy && snapshot.revision == 6u);

  /* Stopping the Service drops an in-flight request instead of staying busy. */
  env.expected_method = H2_GIZCLAW_RPC_SERVER_RUNTIME_GET;
  env.expected_payload = NULL;
  env.expected_payload_len = 0;
  env.response_payload = get_wire;
  env.response_payload_len = sizeof(get_wire);
  h2_atomic_store(&env.run_gate, false);
  assert(h2_gizclaw_debug_refresh(service, 1234) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_debug_snapshot(service, &snapshot) == H2_PAL_OK);
  assert(!snapshot.busy && !strcmp(snapshot.mode, "off"));
  /* After stop no new request is published; the snapshot stays readable. */
  assert(h2_gizclaw_debug_refresh(service, 1234) == H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_debug_snapshot(service, &snapshot) == H2_PAL_OK);
  assert(!snapshot.busy);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

/* Stop the Service from inside the starter's publish window. */
static void debug_race_stop(void* user) {
  h2_gizclaw_service_t* service = user;
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
}

/* Service stop begins after req_do accepted the request but before
 * debug_start published it: the starter must cancel and release the request
 * itself, never publish it, and deinit must still succeed. */
static void test_debug_start_stop_race(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  env.expected_method = H2_GIZCLAW_RPC_SERVER_RUNTIME_GET;
  env.expected_payload = NULL;
  env.expected_payload_len = 0;
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_atomic_store(&env.run_gate, false);
  h2_gizclaw_debug_test_set_publish_hook(debug_race_stop, service);
  assert(h2_gizclaw_debug_refresh(service, 1234) == H2_PAL_ERR_CLOSED);
  h2_gizclaw_debug_test_set_publish_hook(NULL, NULL);
  h2_gizclaw_debug_snapshot_t snapshot;
  assert(h2_gizclaw_debug_snapshot(service, &snapshot) == H2_PAL_OK);
  assert(!snapshot.busy && !snapshot.known);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_debug_set_request_paths(void) {
  const char* modes[] = {"off", "readonly", "fullcontrol", "future-mode"};
  for (unsigned scenario = 0; scenario < 9; ++scenario) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    const char* mode = modes[scenario < 4 ? scenario : 1];
    const size_t len = strlen(mode);
    uint8_t wire[66] = {0x0a, (uint8_t)len};
    memcpy(wire + 2, mode, len);
    env.expected_method = H2_GIZCLAW_RPC_SERVER_RUNTIME_PUT;
    env.expected_payload = wire;
    env.expected_payload_len = len + 2;
    env.response_payload = wire;
    env.response_payload_len = scenario == 4 ? 0 : len + 2;
    if (scenario == 5) --env.response_payload_len;
    env.rpc_remote_error = scenario == 6;
    env.rpc_result = scenario == 7 ? H2_PAL_ERR_TIMEOUT : H2_PAL_OK;
    char input[64];
    strcpy(input, mode);
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_debug_set(service, 1,
                                           (h2_gizclaw_str_t){NULL, 1}, 1234,
                                           &request) == H2_PAL_ERR_INVALID_ARG);
    assert(request == NULL);
    assert(h2_gizclaw_req_create_debug_set(service, 1,
                                           (h2_gizclaw_str_t){input, len}, 1234,
                                           &request) == H2_PAL_OK);
    memset(input, 'X', len);
    h2_gizclaw_debug_state_t state;
    assert(h2_gizclaw_resp_parse_debug_set(request, &state) ==
           H2_PAL_ERR_INVALID_STATE);
    assert(state.mode[0] == '\0');
    assert(h2_atomic_load(&env.rpc_start_count) == 0);
    if (scenario == 8) {
      assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
      assert(h2_gizclaw_resp_parse_debug_set(request, &state) ==
             H2_PAL_ERR_CLOSED);
    } else {
      assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
      assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
      int execution = scenario == 6 ? H2_GIZCLAW_ERR_REMOTE : env.rpc_result;
      assert(h2_gizclaw_req_wait(request, 2000) == execution);
      h2_gizclaw_profile_t profile;
      assert(h2_gizclaw_resp_parse_profile_get(request, &profile) ==
             H2_PAL_ERR_INVALID_ARG);
      int result =
          scenario == 4 || scenario == 5 ? H2_PAL_ERR_FORMAT : execution;
      assert(h2_gizclaw_resp_parse_debug_set(request, &state) == result);
      if (result == H2_PAL_OK)
        assert(strcmp(state.mode, mode) == 0);
      else
        assert(state.mode[0] == '\0');
    }
    h2_gizclaw_req_release(request);
    if (scenario < 4) assert(strcmp(state.mode, mode) == 0);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

static void test_firmware_public_request_paths(void) {
  for (unsigned mode = 0; mode < 14; ++mode) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    const int32_t channel = mode == 1 ? 1000 : mode == 2 ? INT32_MAX : 3;
    gizclaw_rpc_v1_FirmwareGetRequest params = {
        .channel = (gizclaw_rpc_v1_FirmwareChannelName)channel};
    uint8_t input[6], payload[4096];
    pb_ostream_t encoded = pb_ostream_from_buffer(input, sizeof(input));
    assert(
        pb_encode(&encoded, gizclaw_rpc_v1_FirmwareGetRequest_fields, &params));
    env.expected_method = H2_GIZCLAW_RPC_SERVER_FIRMWARE_GET;
    env.expected_payload = input;
    env.expected_payload_len = encoded.bytes_written;
    gizclaw_rpc_v1_FirmwareGetResponse message =
        gizclaw_rpc_v1_FirmwareGetResponse_init_zero;
    message.channel = params.channel;
    message.size = 123;
    message.has_description = mode != 12;
    message.has_version = mode != 12;
    strcpy(message.version, "1.2.3-beta.1+build.42");
    if (mode == 2) {
      memset(message.version, 'a', 128);
      memcpy(message.version, "1.2.3-", 6);
      message.version[128] = 0;
    }
    memset(message.description, 'd', sizeof(message.description) - 1);
    memset(message.url, 'u', sizeof(message.url) - 1);
    memcpy(message.url, "https://", 8);
    memset(message.sha256, 'a', 64);
    if (mode == 3) message.size = -1;
    if (mode == 4) message.channel = 0;
    if (mode == 5) message.sha256[0] = 'g';
    if (mode == 6) message.sha256[63] = 0;
    if (mode == 7) message.url[0] = 0;
    encoded = pb_ostream_from_buffer(payload, sizeof(payload));
    assert(pb_encode(&encoded, gizclaw_rpc_v1_FirmwareGetResponse_fields,
                     &message));
    env.response_payload = payload;
    env.response_payload_len = encoded.bytes_written - (mode == 8 ? 1 : 0);
    if (mode == 13) {
      /* A 129-byte version exceeds the wire/public 128-byte capacity. */
      size_t n = env.response_payload_len;
      payload[n++] = 0x32;
      payload[n++] = 0x81;
      payload[n++] = 0x01;
      memset(payload + n, 'a', 129);
      env.response_payload_len = n + 129;
    }
    if (mode == 11) env.response_payload_len = 0;
    env.rpc_remote_error = mode == 9;
    if (mode == 10) env.rpc_result = H2_PAL_ERR_IO;
    h2_gizclaw_req_t* request = NULL;
    h2_gizclaw_firmware_t result, empty = {0};
    assert(h2_gizclaw_req_create_firmware_get(service, 1, channel, 1234,
                                              &request) == H2_PAL_OK);
    assert(h2_atomic_load(&env.rpc_start_count) == 0);
    assert(h2_gizclaw_resp_parse_firmware_get(request, &result) ==
           H2_PAL_ERR_INVALID_STATE);
    assert(memcmp(&result, &empty, sizeof(result)) == 0);
    h2_gizclaw_req_t* wrong = NULL;
    assert(h2_gizclaw_req_create_profile_get(service, 2, 1234, &wrong) ==
           H2_PAL_OK);
    assert(h2_gizclaw_resp_parse_firmware_get(wrong, &result) ==
           H2_PAL_ERR_INVALID_ARG);
    h2_gizclaw_req_release(wrong);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    const h2_pal_result_t wire_rc = mode == 9    ? H2_GIZCLAW_ERR_REMOTE
                                    : mode == 10 ? H2_PAL_ERR_IO
                                                 : H2_PAL_OK;
    assert(h2_gizclaw_req_wait(request, 2000) == wire_rc);
    const h2_pal_result_t expected = mode <= 2 || mode == 12 ? H2_PAL_OK
                                     : mode == 9 || mode == 10
                                         ? wire_rc
                                         : H2_PAL_ERR_FORMAT;
    assert(h2_gizclaw_resp_parse_firmware_get(request, &result) == expected);
    h2_gizclaw_req_release(request);
    if (expected == H2_PAL_OK) {
      assert(result.channel == channel && result.size == 123);
      assert(result.has_description == message.has_description);
      assert(result.has_version == message.has_version);
      assert(strcmp(result.version,
                    message.has_version ? message.version : "") == 0);
      assert(memcmp(result.url, message.url, sizeof(result.url)) == 0);
      assert(memcmp(result.sha256, message.sha256, sizeof(result.sha256)) == 0);
      assert(strlen(result.description) ==
             (message.has_description ? 1024u : 0u));
    } else {
      assert(memcmp(&result, &empty, sizeof(result)) == 0);
    }
    memset(&result, 0xa5, sizeof(result));
    assert(h2_gizclaw_rpc_firmware_get(service, channel, 1234, &result) ==
           expected);
    assert(h2_atomic_load(&env.rpc_start_count) == 2);
    assert(h2_atomic_load(&env.rpc_destroy_count) == 2);
    if (expected != H2_PAL_OK)
      assert(memcmp(&result, &empty, sizeof(result)) == 0);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    if (expected == H2_PAL_OK)
      assert(result.channel == channel && strcmp(result.url, message.url) == 0);
  }
  h2_gizclaw_req_t* invalid = (h2_gizclaw_req_t*)1;
  assert(h2_gizclaw_req_create_firmware_get(NULL, 0, 0, 1000, &invalid) ==
             H2_PAL_ERR_INVALID_ARG &&
         invalid == NULL);
  assert(h2_gizclaw_req_create_firmware_get(NULL, 0, -1, 1000, &invalid) ==
             H2_PAL_ERR_INVALID_ARG &&
         invalid == NULL);
  assert(h2_gizclaw_req_create_firmware_get(NULL, 0, 3, 1000, &invalid) ==
             H2_PAL_ERR_INVALID_ARG &&
         invalid == NULL);
  assert(h2_gizclaw_resp_parse_firmware_get(NULL, NULL) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_rpc_firmware_get(NULL, 3, 1000, NULL) ==
         H2_PAL_ERR_INVALID_ARG);
}

typedef struct stop_join_test {
  test_env_t* env;
  h2_pal_task_t* tasks[5];
  unsigned starts;
  unsigned start_attempts;
  bool fail_start;
  unsigned start_failure_index;
  unsigned attempts[5];
  unsigned joined[5];
  unsigned failure_index;
  unsigned failures_remaining;
  unsigned notifications;
  unsigned callbacks;
} stop_join_test_t;

static int stop_join_start(void* user, const h2_pal_task_options_t* options,
                           h2_pal_task_entry_t entry, void* ctx,
                           h2_pal_task_t** out) {
  stop_join_test_t* test = user;
  assert(test->starts < 5);
  ++test->start_attempts;
  if (test->fail_start && test->starts == test->start_failure_index) {
    *out = NULL;
    return H2_PAL_ERR_NO_MEMORY;
  }
  static const char* const names[] = {h2_gizclaw_net_task_name,
                                      h2_gizclaw_audio_uplink_task_name,
                                      h2_gizclaw_audio_downlink_task_name,
                                      "$gizclaw/data-up", "$gizclaw/data-down"};
  assert(strcmp(options->name, names[test->starts]) == 0);
  int rc = h2_pal_task_start(h2_desktop_platform_task_api(), options, entry,
                             ctx, out);
  if (rc == H2_PAL_OK) test->tasks[test->starts++] = *out;
  return rc;
}

static int stop_join_retry(void* user, h2_pal_task_t* task) {
  stop_join_test_t* test = user;
  unsigned index = 0;
  while (index < 5 && test->tasks[index] != task) ++index;
  assert(index < 5 && test->joined[index] == 0);
  ++test->attempts[index];
  if (index == test->failure_index && test->failures_remaining != 0) {
    --test->failures_remaining;
    return H2_PAL_ERR_TASK;
  }
  int rc = h2_pal_task_join(h2_desktop_platform_task_api(), task);
  if (rc == H2_PAL_OK) ++test->joined[index];
  return rc;
}

static void stop_join_notification(void* user) {
  stop_join_test_t* test = user;
  assert(pthread_equal(pthread_self(), test->env->app_thread));
  assert(test->callbacks == 0);
  ++test->notifications;
}

static __attribute__((unused)) void
test_service_stop_join_retry_preserves_pending_callbacks(void) {
  for (unsigned failure = 0; failure < 5; ++failure) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    h2_atomic_store(&env.run_gate, false);
    stop_join_test_t test = {
        .env = &env, .failure_index = failure, .failures_remaining = 2};
    const h2_pal_task_vtable_t vt = {.start = stop_join_start,
                                     .join = stop_join_retry};
    const h2_pal_task_api_t tasks = {.user = &test, .vtable = &vt};
    service->config.task = &tasks;
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    assert(test.starts == 5);
    for (unsigned i = 0; i < 4; ++i)
      assert(h2_gizclaw_service_post_internal(service, stop_join_notification,
                                              &test) == H2_PAL_OK);
    assert(h2_gizclaw_service_post_internal(service, stop_join_notification,
                                            &test) == H2_PAL_ERR_WOULD_BLOCK);
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_profile_get(service, 1, 1234, &request) ==
           H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    wait_for_count(&env.rpc_start_count, 1);
    for (unsigned retry = 0; retry < 2; ++retry) {
      assert(h2_gizclaw_service_stop(service) == H2_PAL_ERR_TASK);
      assert(!service->stopped);
      h2_pal_task_t* retained[] = {
          service->net_task, service->uplink_task, service->downlink_task,
          service->data_uplink_task, service->data_downlink_task};
      for (unsigned i = 0; i < 5; ++i) {
        assert(retained[i] == (i < failure ? NULL : test.tasks[i]));
        assert(test.joined[i] == (i < failure ? 1u : 0u));
      }
      assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
      assert(test.callbacks == 0 && test.notifications == 0);
    }
    // Stop settles the request even while all notification slots are full.
    assert(h2_gizclaw_req_wait(request, 2000) == H2_PAL_ERR_CLOSED);
    h2_gizclaw_req_release(request);
    request = NULL;
    assert(h2_gizclaw_req_create_profile_get(service, 2, 1234, &request) ==
           H2_PAL_ERR_CLOSED);
    assert(request == NULL);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(service->net_task == NULL && service->uplink_task == NULL &&
           service->downlink_task == NULL &&
           service->data_uplink_task == NULL &&
           service->data_downlink_task == NULL);
    assert(h2_atomic_load(&env.rpc_destroy_count) == 1);
    assert(h2_atomic_load(&env.cleanup_count) == 1);
    assert(h2_atomic_load(&env.close_count) == 1);
    assert(h2_atomic_load(&env.deinit_count) == 1);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
    for (unsigned i = 0; i < 5; ++i) {
      size_t dispatched = 0;
      assert(h2_gizclaw_service_poll(service, 1, &dispatched) == H2_PAL_OK);
      assert(dispatched == 1);
    }
    assert(test.callbacks == 1 && test.notifications == 4);
    assert(h2_atomic_load(&env.terminal_count) == 0);
    size_t dispatched = 99;
    assert(h2_gizclaw_service_poll(service, 8, &dispatched) == H2_PAL_OK);
    assert(dispatched == 0);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    for (unsigned i = 0; i < 5; ++i) {
      assert(test.joined[i] == 1);
      assert(test.attempts[i] == (i == failure ? 3u : 1u));
    }
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

static void test_service_partial_start_and_join_failures(void) {
  for (unsigned failed_start = 1; failed_start < 5; ++failed_start) {
    for (unsigned failed_join = 0; failed_join < failed_start; ++failed_join) {
      test_env_t env;
      h2_gizclaw_service_t* service = create_profile_service(&env);
      stop_join_test_t test = {.env = &env,
                               .fail_start = true,
                               .start_failure_index = failed_start,
                               .failure_index = failed_join,
                               .failures_remaining = 2};
      const h2_pal_task_vtable_t vt = {.start = stop_join_start,
                                       .join = stop_join_retry};
      const h2_pal_task_api_t tasks = {.user = &test, .vtable = &vt};
      service->config.task = &tasks;
      h2_gizclaw_req_t* request = NULL;
      assert(h2_gizclaw_req_create_profile_get(service, 1, 1234, &request) ==
             H2_PAL_OK);
      // Preserve the original start error, even if automatic stop also fails.
      assert(h2_gizclaw_service_start(service) == H2_PAL_ERR_NO_MEMORY);
      assert(test.starts == failed_start &&
             test.start_attempts == failed_start + 1);
      assert(h2_gizclaw_service_start(service) == H2_PAL_ERR_INVALID_STATE);
      assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) ==
             H2_PAL_ERR_CLOSED);
      assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
      assert(h2_gizclaw_service_stop(service) == H2_PAL_ERR_TASK);
      assert(!service->stopped);
      h2_pal_task_t* retained[] = {
          service->net_task, service->uplink_task, service->downlink_task,
          service->data_uplink_task, service->data_downlink_task};
      for (unsigned i = 0; i < 5; ++i)
        assert(retained[i] ==
               (i >= failed_join && i < failed_start ? test.tasks[i] : NULL));
      assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
      assert(service->net_task == NULL && service->uplink_task == NULL &&
             service->downlink_task == NULL &&
             service->data_uplink_task == NULL &&
             service->data_downlink_task == NULL);
      for (unsigned i = 0; i < 5; ++i) {
        assert(test.joined[i] == (i < failed_start ? 1u : 0u));
        assert(test.attempts[i] == (i == failed_join   ? 3u
                                    : i < failed_start ? 1u
                                                       : 0u));
      }
      size_t dispatched = 99;
      assert(h2_gizclaw_service_poll(service, 1, &dispatched) == H2_PAL_OK);
      assert(dispatched == 0 && h2_atomic_load(&env.terminal_count) == 0);
      assert(h2_atomic_load(&env.rpc_start_count) == 0);
      // A rejected do leaves ownership with the caller, including after stop.
      assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
      h2_gizclaw_req_release(request);
      assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    }
  }
}

static void test_service_terminal_callback_obeys_poll_budget(void) {
  for (unsigned mode = 0; mode < 8; ++mode) {
    const unsigned with_request = mode % 2;
    const unsigned with_terminal = mode < 4;
    const size_t budget = mode % 4 < 2 ? 1 : 2;
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    if (!with_terminal) service->config.terminal = NULL;
    h2_atomic_store(&env.connect_gate, false);
    env.connect_result = H2_PAL_ERR_IO;
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    if (with_request) {
      h2_gizclaw_req_t* request = NULL;
      assert(h2_gizclaw_req_create_profile_get(service, 1, 1234, &request) ==
             H2_PAL_OK);
      assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
      h2_gizclaw_req_release(request);
    }
    h2_atomic_store(&env.connect_gate, true);
    wait_for_count(&env.cleanup_count, 1);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_atomic_load(&env.terminal_count) == 0);
    const size_t expected = with_terminal;
    size_t total = 0;
    do {
      size_t dispatched = 99;
      const size_t before = h2_atomic_load(&env.completion_count) +
                            h2_atomic_load(&env.terminal_count);
      assert(h2_gizclaw_service_poll(service, budget, &dispatched) ==
             H2_PAL_OK);
      const size_t after = h2_atomic_load(&env.completion_count) +
                           h2_atomic_load(&env.terminal_count);
      const size_t remaining = expected - total;
      assert(dispatched == (remaining < budget ? remaining : budget));
      assert(after - before == dispatched);
      total += dispatched;
    } while (total < expected);
    assert(h2_atomic_load(&env.completion_count) == 0u);
    assert(h2_atomic_load(&env.terminal_count) == with_terminal);
    if (with_terminal) assert(env.terminal_result == H2_PAL_ERR_IO);
    // An absent terminal hook consumes no budget and needs no extra empty poll
    // to retire its terminal marker, even when the last request used the
    // budget.
    assert(service->terminal_dispatched);
    size_t dispatched = 99;
    assert(h2_gizclaw_service_poll(service, 1, &dispatched) == H2_PAL_OK);
    assert(dispatched == 0 &&
           h2_atomic_load(&env.terminal_count) == with_terminal);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

static void test_req_profile_no_poll_and_copied_results(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_atomic_store(&env.run_gate, false);
  service->config.operation_capacity = 1u;
  h2_gizclaw_req_t* request = NULL;
  h2_gizclaw_profile_t profile;
  assert(h2_gizclaw_req_create_profile_get(service, 1u, 1234u, &request) ==
         H2_PAL_OK);
  assert(h2_atomic_load(&env.rpc_start_count) == 0u);
  assert(h2_gizclaw_req_wait(request, 0u) == H2_PAL_ERR_INVALID_STATE);
  assert(h2_gizclaw_resp_parse_profile_get(request, &profile) ==
         H2_PAL_ERR_INVALID_STATE);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) ==
         H2_PAL_ERR_INVALID_STATE);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_pal_result_t submit_result =
      h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL);
  if (submit_result != H2_PAL_OK)
    fprintf(stderr, "profile do returned %d after start\n", submit_result);
  assert(submit_result == H2_PAL_OK);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) ==
         H2_PAL_ERR_INVALID_STATE);
  wait_for_count(&env.rpc_start_count, 1u);
  assert(h2_gizclaw_req_wait(request, 0u) == H2_PAL_ERR_TIMEOUT);
  /* The response is deliberately held: finishing a bodyless request must not
   * cancel or prematurely complete it, nor require application polling. */
  assert(h2_gizclaw_req_wait(request, 0u) == H2_PAL_ERR_TIMEOUT);
  h2_atomic_store(&env.run_gate, true);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 0u) == H2_PAL_OK);
  assert(h2_gizclaw_resp_parse_profile_put_name(request, &profile) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_resp_parse_profile_get(request, &profile) == H2_PAL_OK);
  assert(profile.has_name && strcmp(profile.name, "A") == 0);
  h2_gizclaw_req_release(request);
  assert(strcmp(profile.name, "A") == 0);
  /* The synchronous wrapper must complete on this same app thread, without
   * any external service_poll task. */
  for (unsigned i = 0u; i < 100u; ++i)
    assert(h2_gizclaw_rpc_profile_get(service, 1234u, &profile) == H2_PAL_OK);
  assert(strcmp(profile.name, "A") == 0);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_req_callback_reference_and_independent_wait(void) {
  for (unsigned release_early = 0u; release_early < 2u; ++release_early) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    env.release_in_completion = !release_early;
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_profile_get(service, 1u, 1234u, &request) ==
           H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, &env, NULL, NULL,
                             record_req_completion) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
    assert(h2_atomic_load(&env.completion_count) == 0u);
    if (release_early) h2_gizclaw_req_release(request);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
    size_t dispatched = 0u;
    assert(h2_gizclaw_service_poll(service, 8u, &dispatched) == H2_PAL_OK);
    assert(dispatched == 1u && h2_atomic_load(&env.completion_count) == 1u);
    assert(h2_gizclaw_service_poll(service, 8u, &dispatched) == H2_PAL_OK);
    assert(dispatched == 0u);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

static void test_req_dispatch_queue_full_drops_hook_and_settles(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_atomic_store(&env.run_gate, false);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_profile_get(service, 77u, 1234u, &request) ==
         H2_PAL_OK);
  env.release_in_completion = false;
  assert(h2_gizclaw_req_do(request, &env, NULL, NULL, record_req_completion) ==
         H2_PAL_OK);
  wait_for_count(&env.rpc_start_count, 1u);

  const size_t capacity = service->config.operation_capacity * 2u + 1u;
  const h2_gizclaw_dispatch_item_t item = {
      .kind = H2_GIZCLAW_DISPATCH_NOTIFICATION,
      .notify = ignore_notification,
  };
  assert(h2_pal_mutex_lock(service->config.sync, service->mutex) == H2_PAL_OK);
  for (size_t i = 0u; i < capacity; ++i) {
    assert(h2_pal_queue_send(service->config.queue, service->dispatch_queue,
                             &item, H2_PAL_QUEUE_NO_WAIT) == H2_PAL_OK);
    ++service->queued_event_count;
    ++service->dispatch_item_count;
  }
  assert(h2_pal_mutex_unlock(service->config.sync, service->mutex) ==
         H2_PAL_OK);

  h2_atomic_store(&env.run_gate, true);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_ERR_WOULD_BLOCK);
  assert(h2_atomic_load(&env.completion_count) == 0u);
  h2_gizclaw_req_release(request);
  size_t dispatched = 0u;
  assert(h2_gizclaw_service_poll(service, capacity, &dispatched) == H2_PAL_OK);
  assert(dispatched == capacity && h2_atomic_load(&env.completion_count) == 0u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(service->active_count == 0u && service->request_reference_count == 0u);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_req_profile_put_copies_input_and_checks_parser(void) {
  for (unsigned emoji = 0u; emoji < 2u; ++emoji) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    const uint8_t expected[] = {0x0a, 3, emoji ? 0x12 : 0x0a, 1, 'B'};
    env.expected_method = H2_GIZCLAW_RPC_SERVER_INFO_PUT;
    env.expected_payload = expected;
    env.expected_payload_len = sizeof(expected);
    char text[] = "B";
    h2_gizclaw_req_t* request = NULL;
    assert(
        (emoji ? h2_gizclaw_req_create_profile_put_emoji(
                     service, 1u, (h2_gizclaw_str_t){text, 1u}, 1234u, &request)
               : h2_gizclaw_req_create_profile_put_name(
                     service, 1u, (h2_gizclaw_str_t){text, 1u}, 1234u,
                     &request)) == H2_PAL_OK);
    text[0] = 'X';
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
    h2_gizclaw_profile_t profile;
    assert(h2_gizclaw_resp_parse_profile_get(request, &profile) ==
           H2_PAL_ERR_INVALID_ARG);
    assert(h2_gizclaw_resp_parse_profile_put_name(request, &profile) ==
           (emoji ? H2_PAL_ERR_INVALID_ARG : H2_PAL_OK));
    assert(h2_gizclaw_resp_parse_profile_put_emoji(request, &profile) ==
           (emoji ? H2_PAL_OK : H2_PAL_ERR_INVALID_ARG));
    h2_gizclaw_req_release(request);
    text[0] = 'B';
    assert((emoji ? h2_gizclaw_rpc_profile_put_emoji(
                        service, (h2_gizclaw_str_t){text, 1u}, 1234u, &profile)
                  : h2_gizclaw_rpc_profile_put_name(
                        service, (h2_gizclaw_str_t){text, 1u}, 1234u,
                        &profile)) == H2_PAL_OK);
    assert(profile.has_name && strcmp(profile.name, "A") == 0);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

static void test_req_cancel_stop_and_created_lifetime(void) {
  for (unsigned mode = 0u; mode < 4u; ++mode) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    h2_atomic_store(&env.run_gate, false);
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_profile_get(service, 1u, 1234u, &request) ==
           H2_PAL_OK);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    wait_for_count(&env.init_count, 1u);
    if (mode != 0u) {
      assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
      wait_for_count(&env.rpc_start_count, 1u);
      assert(h2_gizclaw_req_wait(request, 1u) == H2_PAL_ERR_TIMEOUT);
    }
    if (mode < 2u) {
      assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
      assert(env.installed_client_cancel != NULL);
      assert(!env.installed_client_cancel(env.installed_client_cancel_user));
      assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_ERR_CLOSED);
      assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
    }
    if (mode == 0u) {
      /* Even on a running Service, canceling a newly created request prevents
       * submission. Error parsing clears the output and never starts the wire.
       */
      assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) ==
             H2_PAL_ERR_INVALID_STATE);
      h2_gizclaw_profile_t profile, empty;
      memset(&profile, 0xA5, sizeof(profile));
      memset(&empty, 0, sizeof(empty));
      assert(h2_gizclaw_resp_parse_profile_get(request, &profile) ==
             H2_PAL_ERR_CLOSED);
      assert(memcmp(&profile, &empty, sizeof(profile)) == 0);
      assert(h2_atomic_load(&env.rpc_start_count) == 0u);
    }
    if (mode == 3u) {
      /* Releasing a running request must not cancel it or leak its results. */
      h2_gizclaw_req_release(request);
      h2_atomic_store(&env.run_gate, true);
      wait_for_count(&env.rpc_destroy_count, 1u);
    }
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    if (mode != 3u) {
      assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
      assert(h2_gizclaw_req_wait(request, 0u) == H2_PAL_ERR_CLOSED);
      h2_gizclaw_req_release(request);
    }
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_profile_get(service, 1u, 1234u, &request) ==
         H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
  h2_gizclaw_req_release(request);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_req_response_errors(void) {
  static const uint8_t malformed[] = {0x0a, 3, 0x12, 1, 'A', 0};
  for (unsigned mode = 0u; mode < 3u; ++mode) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    env.rpc_remote_error = mode == 0u;
    env.rpc_result = mode == 1u ? H2_PAL_ERR_TIMEOUT : H2_PAL_OK;
    if (mode == 2u) {
      env.response_payload = malformed;
      env.response_payload_len = sizeof(malformed);
    }
    const h2_pal_result_t execution =
        mode == 0u ? H2_GIZCLAW_ERR_REMOTE : env.rpc_result;
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_profile_get(service, 1u, 1234u, &request) ==
           H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == execution);
    h2_gizclaw_profile_t profile;
    assert(h2_gizclaw_resp_parse_profile_get(request, &profile) ==
           (mode == 2u ? H2_PAL_ERR_FORMAT : execution));
    assert(!profile.has_name && profile.name[0] == '\0');
    h2_gizclaw_req_release(request);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

typedef struct req_waiter {
  h2_gizclaw_req_t* request;
  h2_pal_result_t result;
} req_waiter_t;

static void* wait_request_thread(void* user) {
  req_waiter_t* waiter = user;
  waiter->result = h2_gizclaw_req_wait(waiter->request, 2000u);
  return NULL;
}

static void test_req_multiple_waiters_and_queued_close(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_atomic_store(&env.run_gate, false);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_profile_get(service, 1u, 1234u, &request) ==
         H2_PAL_OK);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  pthread_t threads[4];
  req_waiter_t waiters[4];
  for (size_t i = 0u; i < 4u; ++i) {
    waiters[i] = (req_waiter_t){.request = request};
    assert(pthread_create(&threads[i], NULL, wait_request_thread,
                          &waiters[i]) == 0);
  }
  h2_atomic_store(&env.run_gate, true);
  for (size_t i = 0u; i < 4u; ++i) {
    assert(pthread_join(threads[i], NULL) == 0);
    assert(waiters[i].result == H2_PAL_OK);
  }
  h2_gizclaw_req_release(request);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);

  /* Connection failure must settle even requests that never reach run(). */
  service = create_profile_service(&env);
  h2_atomic_store(&env.connect_gate, false);
  env.connect_result = H2_PAL_ERR_IO;
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  assert(h2_gizclaw_req_create_profile_get(service, 2u, 1234u, &request) ==
         H2_PAL_OK);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  h2_atomic_store(&env.connect_gate, true);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_ERR_CLOSED);
  assert(h2_atomic_load(&env.rpc_start_count) == 0u);
  h2_gizclaw_req_release(request);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  size_t dispatched = 0u;
  assert(h2_gizclaw_service_poll(service, 8u, &dispatched) == H2_PAL_OK);
  assert(h2_atomic_load(&env.terminal_count) == 1u);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_req_register_and_peer_delete(void) {
  static const uint8_t token_payload[] = {0x0a, 3, 'a', 'b', 'c'};
  static const uint8_t register_payload[] = {0x0a, 7,   'd', 'e', 'f',
                                             'a',  'u', 'l', 't'};
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  env.expected_method = H2_GIZCLAW_RPC_SERVER_REGISTER;
  env.expected_payload = token_payload;
  env.expected_payload_len = sizeof(token_payload);
  env.response_payload = register_payload;
  env.response_payload_len = sizeof(register_payload);
  char token[] = "abc";
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_register(service, 1u, token, 1234u, &request) ==
         H2_PAL_OK);
  token[0] = 'X';
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
  h2_gizclaw_registration_result_t registration;
  assert(h2_gizclaw_resp_parse_register(request, &registration) == H2_PAL_OK);
  assert(strcmp(registration.runtime_profile_name, "default") == 0);
  assert(h2_gizclaw_resp_parse_peer_delete(request) == H2_PAL_ERR_INVALID_ARG);
  h2_gizclaw_req_release(request);
  assert(strcmp(registration.runtime_profile_name, "default") == 0);
  assert(h2_gizclaw_rpc_register(service, "abc", 1234u, &registration) ==
         H2_PAL_OK);
  assert(strcmp(registration.runtime_profile_name, "default") == 0);

  env.expected_method = H2_GIZCLAW_RPC_SERVER_PEER_DELETE;
  env.expected_payload_len = 0u;
  env.response_payload_len = 0u;
  assert(h2_gizclaw_req_create_peer_delete(service, 2u, 1234u, &request) ==
         H2_PAL_OK);
  assert(h2_gizclaw_resp_parse_peer_delete(request) ==
         H2_PAL_ERR_INVALID_STATE);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
  assert(h2_gizclaw_resp_parse_peer_delete(request) == H2_PAL_OK);
  h2_gizclaw_req_release(request);
  assert(h2_gizclaw_rpc_peer_delete(service, 1234u) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static h2_pal_result_t fake_req_clock(void* user, uint64_t* out_ms) {
  test_env_t* env = user;
  *out_ms = h2_atomic_load(&env->clock_ms);
  return H2_PAL_OK;
}

static void test_req_ping_execution_timing(void) {
  static const h2_pal_time_vtable_t vtable = {
      .get_monotonic_ms = fake_req_clock,
      .get_wall_ms = fake_valid_wall,
      .get_wall_status = fake_valid_wall_status};
  static const uint8_t response[] = {0x08, 123};
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  const h2_pal_time_api_t time = {.user = &env, .vtable = &vtable};
  service->client_config.time = &time;
  env.expected_method = H2_GIZCLAW_RPC_ALL_PING;
  env.response_payload = response;
  env.response_payload_len = sizeof(response);
  h2_atomic_store(&env.run_gate, false);
  h2_atomic_store(&env.clock_ms, 100u);
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_ping(service, 1u, 1234u, &request) == H2_PAL_OK);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  /* Time between create and actual execution is not wire RTT. */
  h2_atomic_store(&env.clock_ms, 500u);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  wait_for_count(&env.rpc_start_count, 1u);
  h2_atomic_store(&env.clock_ms, 545u);
  h2_atomic_store(&env.run_gate, true);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
  h2_atomic_store(&env.clock_ms, 9000u);
  h2_gizclaw_ping_result_t ping;
  assert(h2_gizclaw_resp_parse_ping(request, &ping) == H2_PAL_OK);
  assert(ping.round_trip_ms == 45u && ping.server_time_ms == 123);
  h2_gizclaw_req_release(request);
  assert(h2_gizclaw_rpc_ping(service, 1234u, &ping) == H2_PAL_OK);
  assert(ping.round_trip_ms == 0u && ping.server_time_ms == 123);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

typedef struct unary_context_test {
  test_env_t* env;
  const void* tag;
  h2_atomic_uint_t destroys;
} unary_context_test_t;

static void unary_context_test_atomics_init(unary_context_test_t* value) {
  assert(h2_atomic_uint_init(&value->destroys, 0) == H2_ATOMIC_OK);
}

static void unary_context_destroy(void* user) {
  unary_context_test_t* state = user;
  assert(h2_atomic_fetch_add(&state->destroys, 1u) == 0u);
}

static void test_req_unary_context_lifetime(void) {
  static const char tag, wrong_tag;
  /* Successful response, failed response, running cancel, never submitted,
   * caller release before completion, and rejected construction. */
  for (unsigned mode = 0u; mode < 6u; ++mode) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    unary_context_test_t state = {.env = &env, .tag = &tag};
    unary_context_test_atomics_init(&state);
    h2_gizclaw_req_t* request = NULL;
    const h2_pal_result_t created = h2_gizclaw_req_create_rpc_context_internal(
        service, 1u, env.expected_method, &tag, (h2_gizclaw_rpc_bytes_t){0},
        mode == 5u ? 0u : 1234u, unary_context_destroy, &state, &request);
    if (mode == 5u) {
      assert(created == H2_PAL_ERR_INVALID_ARG && request == NULL);
      assert(h2_atomic_load(&state.destroys) == 0u);
      /* Rejected constructors do not consume the caller's context. */
      unary_context_destroy(&state);
    } else {
      assert(created == H2_PAL_OK);
      const void* context = &state;
      assert(h2_gizclaw_req_context_internal(request, &tag, &context) ==
             H2_PAL_ERR_INVALID_STATE);
      assert(context == NULL);
      assert(h2_gizclaw_req_context_internal(request, &wrong_tag, &context) ==
             H2_PAL_ERR_INVALID_ARG);
      if (mode != 3u) {
        h2_atomic_store(&env.run_gate, false);
        env.rpc_result = mode == 1u ? H2_PAL_ERR_IO : H2_PAL_OK;
        assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
        assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
        wait_for_count(&env.rpc_start_count, 1u);
        if (mode == 4u) {
          h2_gizclaw_req_release(request);
          request = NULL;
        } else if (mode == 2u) {
          assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
        }
        h2_atomic_store(&env.run_gate, true);
        if (mode == 4u) {
          wait_for_count(&env.rpc_destroy_count, 1u);
          wait_for_count(&state.destroys, 1u);
        } else {
          h2_pal_result_t expected =
              mode == 2u ? H2_PAL_ERR_CLOSED : env.rpc_result;
          assert(h2_gizclaw_req_wait(request, 2000u) == expected);
          assert(h2_gizclaw_req_context_internal(request, &tag, &context) ==
                 expected);
          assert(context == (expected == H2_PAL_OK ? &state : NULL));
          const h2_gizclaw_rpc_response_t* response = NULL;
          assert(h2_gizclaw_req_response_internal(request, &tag, &response) ==
                 expected);
          if (expected == H2_PAL_OK) {
            assert(response->result_payload_len == env.response_payload_len);
            assert(memcmp(response->result_payload, env.response_payload,
                          response->result_payload_len) == 0);
          } else {
            assert(response == NULL);
          }
        }
      }
      h2_gizclaw_req_release(request);
    }
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_atomic_load(&state.destroys) == 1u);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

typedef struct probe_test {
  test_env_t* env;
  h2_atomic_uint_t destroys;
} probe_test_t;

static void probe_test_atomics_init(probe_test_t* value) {
  assert(h2_atomic_uint_init(&value->destroys, 0) == H2_ATOMIC_OK);
}

static h2_pal_result_t probe_send(void* user, h2_gizclaw_client_t* client,
                                  const h2_gizclaw_cancel_token_t* token) {
  (void)client;
  probe_test_t* state = user;
  h2_atomic_fetch_add(&state->env->async_start_count, 1u);
  return h2_gizclaw_cancel_requested(token) ? H2_PAL_ERR_CLOSED
                                            : state->env->rpc_result;
}

static void probe_destroy(void* user) {
  probe_test_t* state = user;
  assert(h2_atomic_fetch_add(&state->destroys, 1u) == 0u);
}

static void notification_filler(void* user) {
  test_env_t* env = user;
  assert(pthread_equal(pthread_self(), env->app_thread));
  h2_atomic_fetch_add(&env->run_exit_count, 1u);
}

static void test_service_event_queue_backpressure(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 1u);
  h2_atomic_store(&env.connect_gate, false);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_post_internal(service, notification_filler, &env) ==
         H2_PAL_OK);
  h2_atomic_store(&env.connect_gate, true);
  wait_for_count(&env.event_dispatch_count, 2u);
  assert(!h2_atomic_load(&env.event_emitted));
  static const char tag;
  probe_test_t state = {.env = &env};
  probe_test_atomics_init(&state);
  env.rpc_result = H2_PAL_OK;
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_send_internal(service, 1u, 1000u, &tag,
                                             probe_send, probe_destroy, &state,
                                             &request) == H2_PAL_OK);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 1000u) == H2_PAL_OK);
  h2_gizclaw_req_release(request);
  wait_for_count(&state.destroys, 1u);
  assert(h2_atomic_load(&env.event_callback_count) == 0 &&
         h2_atomic_load(&env.run_exit_count) == 0);
  for (unsigned i = 0; i < 2000 && !h2_atomic_load(&env.event_callback_count);
       ++i) {
    size_t dispatched = 0;
    assert(h2_gizclaw_service_poll(service, 8, &dispatched) == H2_PAL_OK);
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  assert(h2_atomic_load(&env.event_callback_count) == 1 &&
         h2_atomic_load(&env.run_exit_count) == 1);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static int fake_req_telemetry_send(void* user,
                                   const gzc_telemetry_frame_t* frame) {
  test_env_t* env = user;
  assert(!pthread_equal(pthread_self(), env->app_thread));
  assert(frame->sequence == 7u && frame->observation_count == 1u);
  assert(frame->observations[0].kind == GZC_TELEMETRY_OBSERVATION_NETWORK);
  assert(frame->observations[0].network.rat.len == 4u);
  assert(memcmp(frame->observations[0].network.rat.data, "wifi", 4u) == 0);
  h2_atomic_fetch_add(&env->rpc_start_count, 1u);
  h2_atomic_fetch_add(&env->clock_ms, 10u);
  return env->rpc_result == H2_PAL_ERR_WOULD_BLOCK ? GZC_ERR_WOULD_BLOCK
         : env->rpc_result == H2_PAL_OK            ? GZC_OK
                                                   : GZC_ERR_WEBRTC;
}

typedef struct device_test_state {
  uint32_t volume;
  unsigned volume_sets;
  h2_atomic_uint_t writes, drains, closes, reboots, write_attempts;
  h2_atomic_uint_t reboot_requests;
  h2_atomic_uint_t wifi_persistent_calls;
  uint32_t reboot_request_delay_ms;
  uint64_t reboot_at_ms;
  bool block_download;
  h2_atomic_bool_t downloading;
  h2_pal_audio_track_t track;
  fixture_t fixture;
  size_t stream_split;
} device_test_state_t;

static void device_test_state_atomics_init(device_test_state_t* value) {
  assert(h2_atomic_uint_init(&value->writes, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->drains, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->closes, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->reboots, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->write_attempts, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->reboot_requests, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->wifi_persistent_calls, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->downloading, 0) == H2_ATOMIC_OK);
}

static int device_volume_get(void* user, uint32_t* out) {
  *out = ((device_test_state_t*)user)->volume;
  return H2_PAL_OK;
}
static int device_volume_set(void* user, uint32_t volume) {
  device_test_state_t* state = user;
  state->volume = volume;
  ++state->volume_sets;
  return H2_PAL_OK;
}
static int device_audio_info(void* user, h2_audio_info_t* out) {
  (void)user;
  *out = (h2_audio_info_t){
      .available = 1,
      .playback_supported = 1,
      .playback_format = {.sample_rate_hz = 16000,
                          .frame_samples_per_channel = 512,
                          .channels = 1,
                          .sample_format = H2_AUDIO_SAMPLE_S16LE}};
  return H2_PAL_OK;
}
static int device_speaker(void* user) {
  (void)user;
  return H2_PAL_OK;
}
static int device_pcm_write(h2_pal_audio_track_t* track,
                            const h2_audio_frame_t* frame,
                            uint32_t timeout_ms) {
  (void)timeout_ms;
  device_test_state_t* state = track->user;
  assert(frame->sample_rate_hz == 16000 && frame->channels == 1);
  assert(frame->bytes == 1024 && frame->samples_per_channel == 512);
  if (h2_atomic_fetch_add(&state->write_attempts, 1) < 2)
    return H2_PAL_ERR_WOULD_BLOCK;
  if (h2_atomic_load(&state->writes) < 2)
    assert(h2_atomic_load(&state->drains) == 0);
  if (h2_atomic_load(&state->writes) == 1) {
    const uint8_t* pcm = frame->data;
    for (size_t i = 896; i < frame->bytes; ++i) assert(pcm[i] == 0);
  }
  h2_atomic_fetch_add(&state->writes, 1);
  return H2_PAL_OK;
}
static int device_pcm_drain(h2_pal_audio_track_t* track, uint32_t timeout_ms) {
  (void)timeout_ms;
  h2_atomic_fetch_add(&((device_test_state_t*)track->user)->drains, 1);
  return H2_PAL_OK;
}
static int device_pcm_close(h2_pal_audio_track_t* track) {
  h2_atomic_fetch_add(&((device_test_state_t*)track->user)->closes, 1);
  return H2_PAL_OK;
}
static int device_track_create(void* user,
                               const h2_audio_track_config_t* config,
                               h2_pal_audio_track_t** out) {
  device_test_state_t* state = user;
  assert(config->allocator == s_env->service->client_config.allocator);
  assert(config->format.sample_rate_hz == 16000);
  assert(config->format.frame_samples_per_channel == 512);
  state->track = (h2_pal_audio_track_t){.user = state,
                                        .write = device_pcm_write,
                                        .drain = device_pcm_drain,
                                        .close = device_pcm_close};
  *out = &state->track;
  return H2_PAL_OK;
}
static h2_pal_result_t device_reboot(void* user, uint32_t reason) {
  (void)h2_pal_time_get_monotonic_ms(
      h2_desktop_platform_time_api(),
      &((device_test_state_t*)user)->reboot_at_ms);
  (void)reason;
  h2_atomic_fetch_add(&((device_test_state_t*)user)->reboots, 1);
  return H2_PAL_OK;
}
static h2_pal_result_t device_request_reboot(void* user, uint32_t delay_ms) {
  device_test_state_t* state = user;
  state->reboot_request_delay_ms = delay_ms;
  h2_atomic_fetch_add(&state->reboot_requests, 1);
  return H2_PAL_OK;
}
static int device_http(void* user, const h2_pal_http_request_t* request,
                       h2_pal_http_response_t* response) {
  device_test_state_t* state = user;
  h2_atomic_store(&state->downloading, true);
  if (state->block_download) {
    while (!h2_pal_http_request_is_canceled(request))
      h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
    return H2_PAL_ERR_CLOSED;
  }
  response->status_code = 200;
  response->content_length = state->fixture.len;
  int rc = request->read_cb(request->user, request, state->fixture.bytes,
                            state->stream_split, state->stream_split,
                            state->fixture.len - state->stream_split);
  /* The HTTP response deliberately cannot complete before PCM is played.
   * This fails a whole-response implementation and exercises ring wrap. */
  for (unsigned i = 0;
       rc == H2_PAL_OK && !h2_atomic_load(&state->writes) && i < 2000; ++i) {
    if (h2_pal_http_request_is_canceled(request)) return H2_PAL_ERR_CLOSED;
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  if (rc != H2_PAL_OK) return rc;
  assert(h2_atomic_load(&state->writes) > 0);
  return request->read_cb(
      request->user, request, state->fixture.bytes + state->stream_split,
      state->fixture.len - state->stream_split, state->fixture.len, 0);
}
static int device_telemetry(void* user, const gzc_telemetry_frame_t* frame) {
  (void)user;
  assert(frame->observation_count == 1);
  assert(frame->observations[0].kind == GZC_TELEMETRY_OBSERVATION_AUDIOPLAYER);
  return GZC_OK;
}
static int device_invoke(h2_gizclaw_service_t* service, int tool,
                         h2_gizclaw_rpc_bytes_t bytes,
                         h2_gizclaw_rpc_provider_response_t* response) {
  memset(response, 0, sizeof(*response));
  for (size_t i = 0; i < service->client_config.tool_handler_count; ++i) {
    const h2_gizclaw_tool_handler_t* handler =
        &service->client_config.tool_handlers[i];
    if ((int)handler->tool == tool)
      return handler->invoke(handler->user, handler->tool, bytes, response);
  }
  response->has_error = true;
  response->error_code = H2_GIZCLAW_RPC_ERROR_UNIMPLEMENTED;
  return H2_PAL_OK;
}
static bool tool_listed(h2_gizclaw_service_t* service, h2_gizclaw_tool_t tool) {
  for (size_t i = 0; i < service->client_config.tool_handler_count; ++i)
    if (service->client_config.tool_handlers[i].tool == tool) return true;
  return false;
}
static int device_mhs(h2_gizclaw_service_t* service, bool write, const char* id,
                      gizclaw_rpc_v1_ClientHwd hwd,
                      const pb_msgdesc_t* payload_fields, const void* payload,
                      const pb_msgdesc_t* reply_fields, void* reply) {
  uint8_t bytes[256], inner[128];
  pb_ostream_t encoder = pb_ostream_from_buffer(bytes, sizeof(bytes));
  assert(pb_encode_tag(&encoder, PB_WT_STRING, 1u));
  assert(pb_encode_string(&encoder, (const pb_byte_t*)id, strlen(id)));
  assert(pb_encode_tag(&encoder, PB_WT_VARINT, 2u));
  assert(pb_encode_varint(&encoder, (uint64_t)hwd));
  if (write) {
    pb_ostream_t inner_encoder = pb_ostream_from_buffer(inner, sizeof(inner));
    assert(payload_fields != NULL && payload != NULL);
    assert(pb_encode(&inner_encoder, payload_fields, payload));
    assert(pb_encode_tag(&encoder, PB_WT_STRING, 3u));
    assert(pb_encode_string(&encoder, inner, inner_encoder.bytes_written));
  }
  h2_gizclaw_rpc_provider_response_t response = {0};
  uint8_t* storage = NULL;
  int rc = h2_gizclaw_mhs_request_internal(
      service->client_config.mhs_devices,
      service->client_config.mhs_device_count, write,
      service->client_config.allocator,
      (h2_gizclaw_rpc_bytes_t){bytes, encoder.bytes_written}, &response,
      &storage);
  if (rc == H2_PAL_OK) {
    pb_istream_t decoder =
        pb_istream_from_buffer(response.payload.data, response.payload.len);
    pb_wire_type_t wire;
    uint32_t tag = 0u;
    bool eof = false;
    assert(pb_decode_tag(&decoder, &wire, &tag, &eof));
    assert(wire == PB_WT_STRING && tag == 1u);
    pb_istream_t nested;
    assert(pb_make_string_substream(&decoder, &nested));
    assert(pb_decode(&nested, reply_fields, reply));
    assert(pb_close_string_substream(&decoder, &nested));
  }
  h2_pal_mem_free(service->client_config.allocator, storage);
  return rc;
}
static int device_call(h2_gizclaw_service_t* service, int method,
                       const pb_msgdesc_t* fields, const void* message,
                       h2_gizclaw_rpc_provider_response_t* response) {
  uint8_t payload[4096];
  pb_ostream_t stream = pb_ostream_from_buffer(payload, sizeof(payload));
  assert(pb_encode(&stream, fields, message));
  assert(device_invoke(service, method,
                       (h2_gizclaw_rpc_bytes_t){payload, stream.bytes_written},
                       response) == H2_PAL_OK);
  return response->has_error ? response->error_code : 0;
}
static gizclaw_rpc_v1_AudioPlayerStatus device_player_status(
    h2_gizclaw_service_t* service) {
  h2_gizclaw_rpc_provider_response_t response;
  gizclaw_rpc_v1_ClientDeviceAudioPlayerGetRequest request = {0};
  assert(device_call(service, H2_GIZCLAW_TOOL_AUDIOPLAYER_GET,
                     gizclaw_rpc_v1_ClientDeviceAudioPlayerGetRequest_fields,
                     &request, &response) == 0);
  gizclaw_rpc_v1_ClientDeviceAudioPlayerGetResponse reply = {0};
  pb_istream_t input =
      pb_istream_from_buffer(response.payload.data, response.payload.len);
  assert(pb_decode(&input,
                   gizclaw_rpc_v1_ClientDeviceAudioPlayerGetResponse_fields,
                   &reply));
  assert(reply.has_value);
  return reply.value;
}
static int device_forget_wifi(void* user) {
  (void)user;
  return H2_PAL_OK;
}
static int device_saved_wifi(void* user, h2_pal_wifi_sta_config_t* out) {
  (void)user;
  *out = (h2_pal_wifi_sta_config_t){.ssid = "fixture-wifi",
                                    .ssid_len = 12,
                                    .password = "test-only",
                                    .password_len = 9};
  return H2_PAL_OK;
}
static int device_wifi_connect_and_save(void* user,
                                        const h2_pal_wifi_sta_config_t* config,
                                        uint32_t timeout_ms) {
  device_test_state_t* state = user;
  assert(config->ssid_len == 7 && !memcmp(config->ssid, "new-net", 7));
  assert(config->password_len == 8 && !memcmp(config->password, "password", 8));
  assert(timeout_ms > 0);
  h2_atomic_fetch_add(&state->wifi_persistent_calls, 1);
  return H2_PAL_ERR_IO; /* An accepted RPC is not a successful durable save. */
}
static bool s_device_wifi_idle;
static int device_wifi_status(void* user, h2_pal_wifi_sta_status_t* out) {
  (void)user;
  if (s_device_wifi_idle) {
    *out = (h2_pal_wifi_sta_status_t){.state = H2_PAL_WIFI_STA_STATE_IDLE,
                                      .rssi = -90};
    return H2_PAL_OK;
  }
  *out = (h2_pal_wifi_sta_status_t){.state = H2_PAL_WIFI_STA_STATE_GOT_IP,
                                    .ssid = "fixture-wifi",
                                    .ssid_len = 12,
                                    .rssi = -42,
                                    .ip_valid = 1,
                                    .ip = {.ip4 = 0xc0000201}};
  return H2_PAL_OK;
}
static h2_pal_result_t device_resolve_sound(void* user, const char* name,
                                            char* out_url, size_t capacity) {
  (void)user;
  (void)name;
  (void)out_url;
  (void)capacity;
  assert(!"uncompleted sound RPC must not reach the worker");
  return H2_PAL_ERR_UNSUPPORTED;
}
static void device_runtime_notify(h2_runtime_t* runtime) {
  (void)h2_runtime_notify(runtime);
  h2_atomic_fetch_add_explicit(&s_runtime_notify_count, 1u, H2_ATOMIC_RELEASE);
}
static h2_runtime_config_t device_test_runtime_config(
    h2_gizclaw_service_t* service, const h2_pal_audio_api_t* audio) {
  return (h2_runtime_config_t){
      .board = "fixture",
      .target = "host",
      .chip = "host",
      .firmware_info = h2_pal_unsupported_firmware_info_api(),
      .mem = service->client_config.allocator,
      .log = h2_pal_unsupported_log_api(),
      .time = service->client_config.time,
      .timer = h2_pal_unsupported_timer_api(),
      .task = h2_pal_unsupported_task_api(),
      .queue = service->config.queue,
      .sync = service->config.sync,
      .fs = h2_pal_unsupported_fs_api(),
      .disk = h2_pal_unsupported_disk_api(),
      .pref = h2_pal_unsupported_pref_api(),
      .crypto = h2_pal_unsupported_crypto_api(),
      .http = h2_pal_unsupported_http_api(),
      .net = h2_pal_unsupported_net_api(),
      .netif = h2_pal_unsupported_netif_api(),
      .mqtt = h2_pal_unsupported_mqtt_api(),
      .webrtc = h2_pal_unsupported_webrtc_api(),
      .wifi_sta = h2_pal_unsupported_wifi_sta_api(),
      .wifi_ap = h2_pal_unsupported_wifi_ap_api(),
      .wifi_csi = h2_pal_unsupported_wifi_csi_api(),
      .wifi_settings = h2_pal_unsupported_wifi_settings_api(),
      .ble_host = h2_pal_unsupported_ble_host_api(),
      .modem = h2_pal_unsupported_modem_api(),
      .power = h2_pal_unsupported_power_api(),
      .display = h2_pal_unsupported_display_api(),
      .audio = audio,
      .audio_decoder = h2_pal_unsupported_audio_decoder_api(),
      .periph = h2_pal_unsupported_periph_api(),
      .button = h2_pal_unsupported_button_api(),
      .touch = h2_pal_unsupported_touch_api(),
      .buzzer = h2_pal_unsupported_buzzer_api(),
      .nfc = h2_pal_unsupported_nfc_api(),
      .nfc_card_emulation = h2_pal_unsupported_nfc_card_emulation_api(),
      .imu = h2_pal_unsupported_imu_api(),
      .gpio_irq = h2_pal_unsupported_gpio_irq_api(),
      .led = h2_pal_unsupported_led_api(),
      .switch_api = h2_pal_unsupported_switch_api(),
      .pwm_switch = h2_pal_unsupported_pwm_switch_api(),
      .input = h2_pal_unsupported_input_api(),
      .system_event = h2_pal_unsupported_system_event_api(),
      .video_decoder = h2_pal_unsupported_video_decoder_api(),
  };
}
static h2_runtime_t* device_test_runtime(h2_gizclaw_service_t* service,
                                         const h2_pal_audio_api_t* audio) {
  const h2_runtime_config_t config = device_test_runtime_config(service, audio);
  h2_runtime_t* runtime = NULL;
  assert(h2_runtime_init(&config, &runtime) == H2_PAL_OK);
  return runtime;
}

/* One battery: Runtime component 7 backed by peripheral 51. */
static int device_battery_mapping(void* user, h2_runtime_component_t filter,
                                  h2_runtime_component_mapping_cb_t cb,
                                  void* cb_user) {
  (void)user;
  if (filter != H2_RUNTIME_COMPONENT_NONE &&
      filter != H2_RUNTIME_COMPONENT_BATTERY)
    return H2_PAL_OK;
  const h2_runtime_component_mapping_entry_t entry = {7u, 51u};
  return cb(cb_user, &entry);
}
static const h2_runtime_component_mapper_vtable_t device_battery_mapper_vtable =
    {.list = device_battery_mapping};
static const h2_runtime_component_mapper_t device_battery_mapper = {
    .vtable = &device_battery_mapper_vtable};

/* Reads one instance into a zeroed reply of `size` bytes. */
static int device_hwd_read(h2_gizclaw_service_t* service, const char* id,
                           gizclaw_rpc_v1_ClientHwd hwd,
                           const pb_msgdesc_t* fields, void* reply,
                           size_t size) {
  memset(reply, 0, size);
  return device_mhs(service, false, id, hwd, NULL, NULL, fields, reply);
}

/* modem.main and battery.main come from the Runtime's snapshots, never from
 * the modem or the battery PAL on the RPC owner, and only when configured. */
static void test_device_modem_and_battery_hwd(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  static h2_app_test_periph_t periph;
  h2_app_test_periph_init(&periph);
  const h2_pal_periph_info_t info = {
      .id = 51u, .type = H2_PAL_PERIPH_TYPE_BATTERY, .name = "battery"};
  h2_app_test_periph_entry_t* battery = NULL;
  assert(h2_app_test_periph_add(&periph, &info, &battery) == H2_PAL_OK);
  battery->battery = (h2_pal_battery_reading_t){
      .flags = H2_PAL_BATTERY_PRESENT | H2_PAL_BATTERY_CHARGING |
               H2_PAL_BATTERY_HAS_PERCENT_X100 | H2_PAL_BATTERY_HAS_VOLTAGE_MV,
      .percent_x100 = 8250u,
      .voltage_mv = 4012};
  h2_runtime_config_t config =
      device_test_runtime_config(service, h2_pal_unsupported_audio_api());
  config.periph = &periph.api;
  config.input = &periph.input;
  config.component_mapper = &device_battery_mapper;
  h2_runtime_t* runtime = NULL;
  assert(h2_runtime_init(&config, &runtime) == H2_PAL_OK);
  assert(h2_runtime_test_poll_sensors(runtime) == H2_PAL_OK);
  service->config.runtime = runtime;
  /* A modem PAL that answers nothing: the Service must not call it. */
  service->client_config.modem = h2_pal_unsupported_modem_api();
  service->client_config.battery_component = 7u;
  assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
  h2_gizclaw_test_set_telemetry_send(device_telemetry, NULL);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);

  gizclaw_rpc_v1_BatteryHwdReadResponse power = {0};
  assert(device_hwd_read(service, "battery.main",
                         gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_BATTERY,
                         gizclaw_rpc_v1_BatteryHwdReadResponse_fields, &power,
                         sizeof(power)) == H2_PAL_OK);
  assert(power.has_percent && power.percent == 82.5);
  assert(power.has_charging && power.charging);
  assert(power.has_voltage_mv && power.voltage_mv == 4012.0);

  /* Nothing reported by the modem yet: there is no snapshot to show. */
  gizclaw_rpc_v1_ModemHwdReadResponse modem = {0};
  assert(device_hwd_read(service, "modem.main",
                         gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_MODEM,
                         gizclaw_rpc_v1_ModemHwdReadResponse_fields, &modem,
                         sizeof(modem)) == H2_PAL_ERR_UNAVAILABLE);

  h2_runtime_system_modem_state_t state = {
      .sim = H2_RUNTIME_SYSTEM_MODEM_SIM_READY,
      .registration = H2_RUNTIME_SYSTEM_MODEM_REGISTRATION_ROAMING,
      .rat = H2_RUNTIME_SYSTEM_MODEM_RAT_LTE,
      .signal_valid = 1u,
      .rssi_dbm = -70,
      .rssi_valid = 1u,
      .rsrp_dbm = -96,
      .rsrp_valid = 1u};
  assert(h2_runtime_test_set_system_modem_state(runtime, &state) == H2_PAL_OK);
  assert(device_hwd_read(service, "modem.main",
                         gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_MODEM,
                         gizclaw_rpc_v1_ModemHwdReadResponse_fields, &modem,
                         sizeof(modem)) == H2_PAL_OK);
  assert(modem.has_sim_present && modem.sim_present);
  assert(modem.has_registered && modem.registered);
  assert(modem.has_rat && !strcmp(modem.rat, "lte"));
  assert(modem.has_rssi_dbm && modem.rssi_dbm == -70);
  /* The serving-cell RSRP decides the bars when there is one. */
  assert(modem.has_signal_level && modem.signal_level == 2u);

  /* No SIM, still searching, no measurement: reported as exactly that. */
  state = (h2_runtime_system_modem_state_t){
      .sim = H2_RUNTIME_SYSTEM_MODEM_SIM_ABSENT,
      .registration = H2_RUNTIME_SYSTEM_MODEM_REGISTRATION_SEARCHING};
  assert(h2_runtime_test_set_system_modem_state(runtime, &state) == H2_PAL_OK);
  assert(device_hwd_read(service, "modem.main",
                         gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_MODEM,
                         gizclaw_rpc_v1_ModemHwdReadResponse_fields, &modem,
                         sizeof(modem)) == H2_PAL_OK);
  assert(modem.has_sim_present && !modem.sim_present);
  assert(modem.has_registered && !modem.registered);
  assert(!modem.has_rat && !modem.has_rssi_dbm && !modem.has_signal_level);

  /* RSSI alone still gives bars. */
  state = (h2_runtime_system_modem_state_t){
      .signal_valid = 1u, .rssi_dbm = -95, .rssi_valid = 1u};
  assert(h2_runtime_test_set_system_modem_state(runtime, &state) == H2_PAL_OK);
  assert(device_hwd_read(service, "modem.main",
                         gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_MODEM,
                         gizclaw_rpc_v1_ModemHwdReadResponse_fields, &modem,
                         sizeof(modem)) == H2_PAL_OK);
  assert(modem.has_signal_level && modem.signal_level == 2u);
  assert(!modem.has_sim_present && !modem.has_registered);

  /* A battery taken out, or a failed reading, is not reported as a value. */
  battery->battery.flags = 0u;
  assert(h2_runtime_test_poll_sensors(runtime) == H2_PAL_OK);
  assert(device_hwd_read(service, "battery.main",
                         gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_BATTERY,
                         gizclaw_rpc_v1_BatteryHwdReadResponse_fields, &power,
                         sizeof(power)) == H2_PAL_ERR_UNAVAILABLE);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);

  /* Without the configuration there are no such instances at all. */
  service = create_profile_service(&env);
  service->config.runtime = runtime;
  service->client_config.model = "fixture";
  assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  assert(device_hwd_read(service, "modem.main",
                         gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_MODEM,
                         gizclaw_rpc_v1_ModemHwdReadResponse_fields, &modem,
                         sizeof(modem)) == H2_PAL_ERR_NOT_FOUND);
  assert(device_hwd_read(service, "battery.main",
                         gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_BATTERY,
                         gizclaw_rpc_v1_BatteryHwdReadResponse_fields, &power,
                         sizeof(power)) == H2_PAL_ERR_NOT_FOUND);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_test_set_telemetry_send(NULL, NULL);
  h2_runtime_deinit(runtime);
}
/* The local playlist entries carry spans, so the tests need the same NUL
 * terminated literal to span conversion an application writes. */
static h2_gizclaw_str_t device_span(const char* s) {
  return (h2_gizclaw_str_t){s, strlen(s)};
}
/* Durable Preference bytes survive new Runtime instances; radio is a PAL fake.
 */
typedef struct remote_wifi_fixture {
  uint8_t blob[920];
  size_t len;
  h2_pal_pref_namespace_t ns;
  h2_pal_wifi_sta_config_t legacy;
  bool has_legacy;
  h2_atomic_uint_t calls;
  int connect_result;
} remote_wifi_fixture_t;
static int remote_wifi_close(h2_pal_pref_namespace_t* ns) {
  (void)ns;
  return H2_PAL_OK;
}
static int remote_wifi_get_blob(h2_pal_pref_namespace_t* ns,
                                const h2_pal_mem_api_t* mem, const char* key,
                                void** out, size_t* len) {
  remote_wifi_fixture_t* f = ns->user;
  assert(!strcmp(key, "saved_v1"));
  if (!f->len) return H2_PAL_ERR_NOT_FOUND;
  *out = h2_pal_mem_alloc(mem, f->len);
  assert(*out != NULL);
  *len = f->len;
  memcpy(*out, f->blob, f->len);
  return H2_PAL_OK;
}
static int remote_wifi_set_blob(h2_pal_pref_namespace_t* ns, const char* key,
                                const void* data, size_t len) {
  remote_wifi_fixture_t* f = ns->user;
  assert(!strcmp(key, "saved_v1") && len == sizeof(f->blob));
  memcpy(f->blob, data, len);
  f->len = len;
  return H2_PAL_OK;
}
static int remote_wifi_pref(void* user, const char* name,
                            h2_pal_pref_open_mode_t mode,
                            h2_pal_pref_namespace_t** out) {
  remote_wifi_fixture_t* f = user;
  (void)mode;
  assert(!strcmp(name, "h2runtime_wifi"));
  f->ns = (h2_pal_pref_namespace_t){.user = f,
                                    .close = remote_wifi_close,
                                    .get_blob = remote_wifi_get_blob,
                                    .set_blob = remote_wifi_set_blob,
                                    .commit = remote_wifi_close};
  *out = &f->ns;
  return H2_PAL_OK;
}
static int remote_wifi_get(void* user, h2_pal_wifi_sta_config_t* out) {
  remote_wifi_fixture_t* f = user;
  *out = f->legacy;
  return f->has_legacy ? H2_PAL_OK : H2_PAL_ERR_NOT_FOUND;
}
static int remote_wifi_clear(void* user) {
  remote_wifi_fixture_t* f = user;
  f->has_legacy = false;
  memset(&f->legacy, 0, sizeof(f->legacy));
  return H2_PAL_OK;
}
static int remote_wifi_connect(void* user,
                               const h2_pal_wifi_sta_config_t* config,
                               uint32_t timeout) {
  remote_wifi_fixture_t* f = user;
  assert(timeout > 0u);
  if (f->connect_result == H2_PAL_OK) {
    f->legacy = *config;
    f->has_legacy = true;
  }
  h2_atomic_fetch_add(&f->calls, 1u);
  return f->connect_result;
}
static size_t remote_wifi_list(h2_gizclaw_service_t* service, char first[33]) {
  h2_gizclaw_rpc_provider_response_t response;
  gizclaw_rpc_v1_ClientWifiSavedListRequest request = {0};
  assert(device_call(service, H2_GIZCLAW_TOOL_WIFI_SAVED_LIST,
                     gizclaw_rpc_v1_ClientWifiSavedListRequest_fields, &request,
                     &response) == 0);
  gizclaw_rpc_v1_ClientWifiSavedListResponse list = {0};
  pb_istream_t input =
      pb_istream_from_buffer(response.payload.data, response.payload.len);
  assert(pb_decode(&input, gizclaw_rpc_v1_ClientWifiSavedListResponse_fields,
                   &list));
  strcpy(first, list.networks_count ? list.networks[0].ssid : "");
  return list.networks_count;
}
static void test_remote_wifi_runtime_persistence(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  remote_wifi_fixture_t f = {0};
  assert(h2_atomic_uint_init(&f.calls, 0u) == H2_ATOMIC_OK);
  const h2_pal_pref_vtable_t pv = {.open = remote_wifi_pref};
  const h2_pal_pref_api_t pref = {&f, &pv};
  const h2_pal_wifi_settings_vtable_t sv = {
      .get_saved_sta_config = remote_wifi_get,
      .clear_saved_sta_config = remote_wifi_clear};
  const h2_pal_wifi_settings_api_t settings = {&f, &sv};
  const h2_pal_wifi_sta_vtable_t wv = {.connect_and_save = remote_wifi_connect};
  const h2_pal_wifi_sta_api_t wifi = {&f, &wv};
  h2_runtime_config_t config =
      device_test_runtime_config(service, h2_pal_unsupported_audio_api());
  config.pref = &pref;
  config.wifi_sta = &wifi;
  config.wifi_settings = &settings;
  h2_runtime_t* runtime = NULL;
  assert(h2_runtime_init(&config, &runtime) == H2_PAL_OK);
  service->config.runtime = runtime;
  service->client_config.wifi = runtime->wifi_sta;
  service->client_config.wifi_settings = runtime->wifi_settings;
  service->client_config.model = "fixture";
  assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
  gizclaw_rpc_v1_ClientWifiConnectRequest connect = {.has_passphrase = true};
  strcpy(connect.ssid, "single-network");
  strcpy(connect.passphrase, "test-pass");
  h2_gizclaw_rpc_provider_response_t response;
  /* A response that never reached the caller cannot commit a deferred action.
   */
  assert(device_call(service, H2_GIZCLAW_TOOL_WIFI_CONNECT,
                     gizclaw_rpc_v1_ClientWifiConnectRequest_fields, &connect,
                     &response) == 0);
  response.on_complete(response.complete_user, H2_PAL_ERR_IO);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  assert(device_call(service, H2_GIZCLAW_TOOL_WIFI_CONNECT,
                     gizclaw_rpc_v1_ClientWifiConnectRequest_fields, &connect,
                     &response) == 0);
  response.on_complete(response.complete_user, H2_PAL_OK);
  h2_runtime_wifi_saved_network_t list[8];
  size_t count = 0;
  for (unsigned i = 0; i < 3000; ++i) {
    unsigned revision = 0u;
    assert(h2_runtime_wifi_saved_revision(runtime, &revision) == H2_PAL_OK);
    /* Wait like the product observer: a list read before provisioning owns
     * admission can make the deferred action legitimately return BUSY. */
    if (revision != 0u &&
        h2_runtime_wifi_saved_list(runtime, list, 8, &count) == H2_PAL_OK &&
        count == 1)
      break;
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
  }
  assert(count == 1 && !strcmp(list[0].config.ssid, "single-network"));
  assert(h2_atomic_load(&f.calls) == 1u && f.has_legacy);
  char first[33];
  assert(remote_wifi_list(service, first) == 1 &&
         !strcmp(first, "single-network"));
  const h2_pal_wifi_sta_config_t other = {.ssid = "other", .ssid_len = 5};
  assert(h2_runtime_wifi_saved_save(runtime, &other) == H2_PAL_OK);
  assert(remote_wifi_list(service, first) == 2 && !strcmp(first, "other"));
  gizclaw_rpc_v1_ClientWifiSavedForgetRequest forget = {0};
  strcpy(forget.ssid, "single-network");
  assert(device_call(service, H2_GIZCLAW_TOOL_WIFI_SAVED_FORGET,
                     gizclaw_rpc_v1_ClientWifiSavedForgetRequest_fields,
                     &forget, &response) == 0);
  assert(!f.has_legacy && remote_wifi_list(service, first) == 1 &&
         !strcmp(first, "other"));
  /* Rejecting a later connection preserves the remaining known-good set. */
  f.connect_result = H2_PAL_ERR_IO;
  for (unsigned i = 0; i < 3000; ++i) {
    if (device_call(service, H2_GIZCLAW_TOOL_WIFI_CONNECT,
                    gizclaw_rpc_v1_ClientWifiConnectRequest_fields, &connect,
                    &response) == 0)
      break;
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
  }
  assert(response.on_complete != NULL);
  response.on_complete(response.complete_user, H2_PAL_OK);
  for (unsigned i = 0; i < 3000 && h2_atomic_load(&f.calls) < 2u; ++i)
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_atomic_load(&f.calls) == 2u);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_runtime_deinit(runtime);
  assert(h2_runtime_init(&config, &runtime) == H2_PAL_OK);
  assert(h2_runtime_wifi_saved_list(runtime, list, 8, &count) == H2_PAL_OK &&
         count == 1);
  assert(!strcmp(list[0].config.ssid, "other") && !f.has_legacy);
  h2_runtime_deinit(runtime);
  h2_atomic_uint_destroy(&f.calls);
}

static void test_device_provider_pal_and_player(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  device_test_state_t state = {.volume = 60};
  device_test_state_atomics_init(&state);
  make_packet(&state.fixture, 1);
  headers(&state.fixture, 123, 1, 0, 0);
  packet_page(&state.fixture, 0, 960, 123, 2, state.fixture.packet,
              state.fixture.packet_len);
  packet_page(&state.fixture, 0, 1920, 123, 3, state.fixture.packet,
              state.fixture.packet_len);
  state.stream_split = state.fixture.len;
  packet_page(&state.fixture, 4, 2880, 123, 4, state.fixture.packet,
              state.fixture.packet_len);
  const h2_pal_audio_vtable_t audio_vtable = {
      .get_info = device_audio_info,
      .get_speaker_volume_percent = device_volume_get,
      .set_speaker_volume_percent = device_volume_set,
      .start_speaker = device_speaker,
      .create_track = device_track_create};
  const h2_pal_audio_api_t audio = {.user = &state, .vtable = &audio_vtable};
  const h2_pal_http_vtable_t http_vtable = {.request = device_http};
  const h2_pal_http_api_t http = {.user = &state, .vtable = &http_vtable};
  const h2_pal_power_vtable_t power_vtable = {.reboot = device_reboot};
  const h2_pal_power_api_t power = {.user = &state, .vtable = &power_vtable};
  const h2_pal_wifi_settings_vtable_t settings_vtable = {
      .get_saved_sta_config = device_saved_wifi,
      .clear_saved_sta_config = device_forget_wifi};
  const h2_pal_wifi_settings_api_t settings = {.vtable = &settings_vtable};
  const h2_pal_wifi_sta_vtable_t wifi_vtable = {
      .get_status = device_wifi_status,
      .connect_and_save = device_wifi_connect_and_save};
  const h2_pal_wifi_sta_api_t wifi = {.user = &state, .vtable = &wifi_vtable};
  service->client_config.wifi = &wifi;
  service->client_config.wifi_settings = &settings;
  h2_runtime_t* runtime = device_test_runtime(service, &audio);
  service->config.runtime = runtime;
  h2_gizclaw_service_test_set_runtime_notify(device_runtime_notify);
  service->client_config.audio = runtime->audio;
  /* No power PAL at first: the hook alone must make reboot supported. */
  service->client_config.power = NULL;
  service->client_config.http = &http;
  service->client_config.audio_buffer_bytes = 32;
  service->client_config.audio_prebuffer_bytes = 1;
  service->client_config.model = "fixture";
  service->client_config.user = &state;
  const h2_gizclaw_vtable_t supplemental = {
      .resolve_sound_url = device_resolve_sound,
      .request_reboot = device_request_reboot,
  };
  service->client_config.vtable = &supplemental;
  assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
  h2_gizclaw_test_set_telemetry_send(device_telemetry, NULL);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  /* Nothing queued yet: an empty playlist must be reported as such, with no
   * current index invented, and every new entry point rejects NULL. */
  static h2_gizclaw_player_playlist_t queue;
  memset(&queue, 0, sizeof(queue));
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(queue.item_count == 0 && !queue.has_current_index);
  assert(queue.playlist_revision == 0 && !strcmp(queue.repeat, "off"));
  assert(h2_gizclaw_player_playlist_snapshot(NULL, &queue) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_playlist_snapshot(service, NULL) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_play_index(NULL, 0) == H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_play_index(service, 0) == H2_PAL_ERR_INVALID_ARG);
  static h2_gizclaw_player_playlist_entry_t
      entries[H2_GIZCLAW_PLAYER_PLAYLIST_MAX_ITEMS + 1];
  memset(entries, 0, sizeof(entries));
  entries[0].url = device_span("https://example.test/local.ogg");
  assert(h2_gizclaw_player_playlist_set(NULL, entries, 1) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_playlist_set(service, NULL, 1) ==
         H2_PAL_ERR_INVALID_ARG);
  /* A NULL array is only a mistake when it is supposed to carry items. */
  assert(h2_gizclaw_player_playlist_set(service, NULL, 0) == H2_PAL_OK);
  assert(h2_gizclaw_player_repeat_set(NULL, device_span("all")) ==
         H2_PAL_ERR_INVALID_ARG);
  h2_gizclaw_rpc_provider_response_t response;
  /* Bypass the generated encoder to exercise an overlong wire string. */
  uint8_t overlong_sound[35] = {0x0a, 33};
  memset(overlong_sound + 2, 's', 33);
  assert(device_invoke(
             service, H2_GIZCLAW_TOOL_SOUND_PLAY,
             (h2_gizclaw_rpc_bytes_t){overlong_sound, sizeof(overlong_sound)},
             &response) == H2_PAL_OK);
  assert(response.has_error &&
         response.error_code == H2_GIZCLAW_RPC_ERROR_INVALID_ARGUMENT);
  assert(response.on_complete == NULL);
  gizclaw_rpc_v1_ClientDeviceSoundPlayRequest sound = {0};
  memset(sound.sound, 's', sizeof(sound.sound) - 1u);
  assert(device_call(service, H2_GIZCLAW_TOOL_SOUND_PLAY,
                     gizclaw_rpc_v1_ClientDeviceSoundPlayRequest_fields, &sound,
                     &response) == 0);
  assert(response.on_complete != NULL);
  response.on_complete(response.complete_user, H2_PAL_ERR_CLOSED);
  gizclaw_rpc_v1_WifiHwdReadResponse wifi_hwd = {0};
  assert(device_mhs(service, false, "wifi.main",
                    gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_WIFI, NULL, NULL,
                    gizclaw_rpc_v1_WifiHwdReadResponse_fields,
                    &wifi_hwd) == H2_PAL_OK);
  assert(wifi_hwd.has_connected && wifi_hwd.connected &&
         wifi_hwd.has_rssi_dbm && wifi_hwd.rssi_dbm == -42 && wifi_hwd.has_ip &&
         !strcmp(wifi_hwd.ip, "192.0.2.1"));
  /* Without an association there is no signal to report, only its absence. */
  s_device_wifi_idle = true;
  memset(&wifi_hwd, 0, sizeof(wifi_hwd));
  assert(device_mhs(service, false, "wifi.main",
                    gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_WIFI, NULL, NULL,
                    gizclaw_rpc_v1_WifiHwdReadResponse_fields,
                    &wifi_hwd) == H2_PAL_OK);
  assert(wifi_hwd.has_connected && !wifi_hwd.connected &&
         !wifi_hwd.has_rssi_dbm && !wifi_hwd.has_ip && !wifi_hwd.has_ssid);
  s_device_wifi_idle = false;
  pb_istream_t wifi_input;
  gizclaw_rpc_v1_ClientWifiSavedListRequest saved_request = {0};
  assert(device_call(service, H2_GIZCLAW_TOOL_WIFI_SAVED_LIST,
                     gizclaw_rpc_v1_ClientWifiSavedListRequest_fields,
                     &saved_request, &response) == 0);
  gizclaw_rpc_v1_ClientWifiSavedListResponse saved_reply = {0};
  wifi_input =
      pb_istream_from_buffer(response.payload.data, response.payload.len);
  assert(pb_decode(&wifi_input,
                   gizclaw_rpc_v1_ClientWifiSavedListResponse_fields,
                   &saved_reply));
  assert(saved_reply.networks_count == 1 &&
         !strcmp(saved_reply.networks[0].ssid, "fixture-wifi"));
  gizclaw_rpc_v1_ClientWifiConnectRequest connect_request = {.has_passphrase =
                                                                 true};
  strcpy(connect_request.ssid, "new-net");
  strcpy(connect_request.passphrase, "password");
  assert(device_call(service, H2_GIZCLAW_TOOL_WIFI_CONNECT,
                     gizclaw_rpc_v1_ClientWifiConnectRequest_fields,
                     &connect_request, &response) == 0);
  assert(response.on_complete);
  response.on_complete(response.complete_user, H2_PAL_OK);
  for (unsigned int i = 0;
       i < 3000 && !h2_atomic_load(&state.wifi_persistent_calls); ++i)
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  assert(h2_atomic_load(&state.wifi_persistent_calls) == 1);
  gizclaw_rpc_v1_ClientWifiSavedForgetRequest forget = {0};
  strcpy(forget.ssid, "other");
  assert(device_call(service, H2_GIZCLAW_TOOL_WIFI_SAVED_FORGET,
                     gizclaw_rpc_v1_ClientWifiSavedForgetRequest_fields,
                     &forget, &response) == H2_GIZCLAW_RPC_ERROR_NOT_FOUND);
  gizclaw_rpc_v1_SpeakerHwdWriteRequest volume = {.has_volume_percent = true,
                                                  .volume_percent = 42u,
                                                  .has_muted = true,
                                                  .muted = true};
  gizclaw_rpc_v1_SpeakerHwdWriteResponse speaker_reply = {0};
  unsigned volume_sets_before = state.volume_sets;
  assert(device_mhs(service, true, "speaker.main",
                    gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_SPEAKER,
                    gizclaw_rpc_v1_SpeakerHwdWriteRequest_fields, &volume,
                    gizclaw_rpc_v1_SpeakerHwdWriteResponse_fields,
                    &speaker_reply) == H2_PAL_OK);
  assert(state.volume_sets == volume_sets_before + 1u);
  assert(state.volume == 0);
  assert(speaker_reply.has_applied &&
         speaker_reply.applied.has_volume_percent &&
         speaker_reply.applied.volume_percent == 42u &&
         speaker_reply.applied.has_muted && speaker_reply.applied.muted);
  gizclaw_rpc_v1_ClientDeviceStatusGetResponse status = {0};
  pb_istream_t input;
  /* A local Runtime/PAL adjustment must supersede the preceding RPC mute. */
  assert(h2_pal_audio_set_speaker_volume_percent(runtime->audio, 73) ==
         H2_PAL_OK);
  gizclaw_rpc_v1_ClientDeviceStatusGetRequest get_status = {0};
  assert(device_call(service, H2_GIZCLAW_TOOL_DEVICE_STATUS_GET,
                     gizclaw_rpc_v1_ClientDeviceStatusGetRequest_fields,
                     &get_status, &response) == 0);
  input = pb_istream_from_buffer(response.payload.data, response.payload.len);
  memset(&status, 0, sizeof(status));
  assert(pb_decode(&input, gizclaw_rpc_v1_ClientDeviceStatusGetResponse_fields,
                   &status));
  assert(status.value.has_volume && status.value.volume == 73 &&
         !status.value.muted);
  volume.volume_percent = 101u;
  assert(device_mhs(service, true, "speaker.main",
                    gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_SPEAKER,
                    gizclaw_rpc_v1_SpeakerHwdWriteRequest_fields, &volume,
                    gizclaw_rpc_v1_SpeakerHwdWriteResponse_fields,
                    &speaker_reply) == H2_PAL_ERR_INVALID_ARG);
  static gizclaw_rpc_v1_ClientDeviceAudioPlayerPlaylistSetRequest playlist;
  memset(&playlist, 0, sizeof(playlist));
  playlist.items_count = 1;
  strcpy(playlist.items[0].url, "https://example.test/music.ogg");
  assert(device_call(
             service, H2_GIZCLAW_TOOL_AUDIOPLAYER_PLAYLIST_SET,
             gizclaw_rpc_v1_ClientDeviceAudioPlayerPlaylistSetRequest_fields,
             &playlist, &response) == 0);
  uint32_t revision = device_player_status(service).playlist_revision;
  strcpy(playlist.items[0].url, "http://example.test/not-https");
  assert(device_call(
             service, H2_GIZCLAW_TOOL_AUDIOPLAYER_PLAYLIST_SET,
             gizclaw_rpc_v1_ClientDeviceAudioPlayerPlaylistSetRequest_fields,
             &playlist, &response) == H2_GIZCLAW_RPC_ERROR_INVALID_ARGUMENT);
  assert(device_player_status(service).playlist_revision == revision);
  gizclaw_rpc_v1_ClientDeviceAudioPlayerPlayRequest play = {0};
  assert(device_call(service, H2_GIZCLAW_TOOL_AUDIOPLAYER_PLAY,
                     gizclaw_rpc_v1_ClientDeviceAudioPlayerPlayRequest_fields,
                     &play, &response) == 0);
  assert(response.on_complete);
  response.on_complete(response.complete_user, H2_PAL_OK);
  bool ended = false;
  for (unsigned i = 0; i < 3000; ++i) {
    gizclaw_rpc_v1_AudioPlayerStatus s = device_player_status(service);
    if (!strcmp(s.state, "ended")) {
      assert(s.position_ms > 0);
      ended = true;
      break;
    }
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  assert(ended && h2_atomic_load(&state.writes) == 2);
  assert(h2_atomic_load(&state.write_attempts) == 4);
  assert(h2_atomic_load(&state.drains) == 1);
  assert(h2_atomic_load(&state.closes) == 1);
  h2_gizclaw_player_status_t local = {0};
  assert(h2_gizclaw_player_get_status(service, &local) == H2_PAL_OK);
  assert(!strcmp(local.state, "ended") && local.position_ms == 60);
  assert(
      h2_gizclaw_player_play(service, (h2_gizclaw_str_t){"http://bad", 10}) ==
      H2_PAL_ERR_INVALID_ARG);
  const char* url = "https://example.test/local.ogg";
  assert(h2_gizclaw_player_play(
             service, (h2_gizclaw_str_t){url, strlen(url)}) == H2_PAL_OK);
  assert(h2_gizclaw_player_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_player_get_status(service, &local) == H2_PAL_OK);
  assert(!strcmp(local.state, "stopped"));
  assert(h2_gizclaw_ota_start(service, 3, (h2_gizclaw_str_t){0}) ==
         H2_PAL_ERR_UNSUPPORTED);
  state.block_download = true;
  h2_atomic_store(&state.downloading, false);
  /* A pushed album must be readable without a round trip, and selectable. */
  memset(&playlist, 0, sizeof(playlist));
  playlist.items_count = 3;
  for (unsigned i = 0; i < 3; ++i) {
    (void)snprintf(playlist.items[i].url, sizeof(playlist.items[i].url),
                   "https://example.test/track%u.ogg", i);
    playlist.items[i].has_title = true;
    (void)snprintf(playlist.items[i].title, sizeof(playlist.items[i].title),
                   "Track %u", i);
  }
  playlist.items[0].has_source_ref = true;
  strcpy(playlist.items[0].source_ref, "album:1");
  assert(device_call(
             service, H2_GIZCLAW_TOOL_AUDIOPLAYER_PLAYLIST_SET,
             gizclaw_rpc_v1_ClientDeviceAudioPlayerPlaylistSetRequest_fields,
             &playlist, &response) == 0);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(queue.item_count == 3 && !queue.has_current_index);
  assert(queue.items[0].has_title && !strcmp(queue.items[0].title, "Track 0"));
  assert(queue.items[2].has_title && !strcmp(queue.items[2].title, "Track 2"));
  assert(queue.items[0].has_source_ref &&
         !strcmp(queue.items[0].source_ref, "album:1"));
  assert(!queue.items[1].has_source_ref && queue.items[1].source_ref[0] == 0);
  const uint32_t set_revision = queue.playlist_revision;
  assert(set_revision != 0);
  assert(h2_gizclaw_player_get_status(service, &local) == H2_PAL_OK);
  assert(!local.has_current_index && local.playlist_length == 3 &&
         local.playlist_revision == set_revision);
  static gizclaw_rpc_v1_ClientDeviceAudioPlayerPlaylistAppendRequest extra;
  memset(&extra, 0, sizeof(extra));
  extra.items_count = 1;
  strcpy(extra.items[0].url, "https://example.test/bonus.ogg");
  extra.items[0].has_title = true;
  strcpy(extra.items[0].title, "Bonus");
  assert(device_call(
             service, H2_GIZCLAW_TOOL_AUDIOPLAYER_PLAYLIST_APPEND,
             gizclaw_rpc_v1_ClientDeviceAudioPlayerPlaylistAppendRequest_fields,
             &extra, &response) == 0);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(queue.item_count == 4 && queue.playlist_revision != set_revision);
  assert(!strcmp(queue.items[0].title, "Track 0") &&
         !strcmp(queue.items[3].title, "Bonus"));
  assert(!queue.has_current_index);
  /* The snapshot must follow the repeat mode the server selects, not stay at
   * the value it was initialised with. */
  gizclaw_rpc_v1_ClientDeviceAudioPlayerModeSetRequest mode = {0};
  strcpy(mode.repeat, "all");
  assert(
      device_call(service, H2_GIZCLAW_TOOL_AUDIOPLAYER_MODE_SET,
                  gizclaw_rpc_v1_ClientDeviceAudioPlayerModeSetRequest_fields,
                  &mode, &response) == 0);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(!strcmp(queue.repeat, "all"));
  strcpy(mode.repeat, "one");
  assert(
      device_call(service, H2_GIZCLAW_TOOL_AUDIOPLAYER_MODE_SET,
                  gizclaw_rpc_v1_ClientDeviceAudioPlayerModeSetRequest_fields,
                  &mode, &response) == 0);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(!strcmp(queue.repeat, "one"));
  /* A rejected mode must leave the reported mode alone. */
  strcpy(mode.repeat, "mix");
  assert(
      device_call(service, H2_GIZCLAW_TOOL_AUDIOPLAYER_MODE_SET,
                  gizclaw_rpc_v1_ClientDeviceAudioPlayerModeSetRequest_fields,
                  &mode, &response) == H2_GIZCLAW_RPC_ERROR_INVALID_ARGUMENT);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(!strcmp(queue.repeat, "one") && queue.item_count == 4);
  strcpy(mode.repeat, "off");
  assert(
      device_call(service, H2_GIZCLAW_TOOL_AUDIOPLAYER_MODE_SET,
                  gizclaw_rpc_v1_ClientDeviceAudioPlayerModeSetRequest_fields,
                  &mode, &response) == 0);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(!strcmp(queue.repeat, "off"));
  /* The device must be able to write the queue itself, so "the user picked an
   * album" reaches exactly the state a pushed playlist reaches. */
  const uint32_t pushed_revision = queue.playlist_revision;
  memset(entries, 0, sizeof(entries));
  entries[0].url = device_span("https://example.test/local0.ogg");
  entries[0].title = device_span("Local 0");
  entries[0].source_ref = device_span("album:local");
  entries[1].url = device_span("https://example.test/local1.ogg");
  entries[1].title = device_span("Local 1");
  assert(h2_gizclaw_player_playlist_set(service, entries, 2) == H2_PAL_OK);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(queue.item_count == 2 && queue.playlist_revision != pushed_revision);
  assert(queue.items[0].has_title && !strcmp(queue.items[0].title, "Local 0"));
  assert(queue.items[1].has_title && !strcmp(queue.items[1].title, "Local 1"));
  assert(queue.items[0].has_source_ref &&
         !strcmp(queue.items[0].source_ref, "album:local"));
  assert(!queue.items[1].has_source_ref && queue.items[1].source_ref[0] == 0);
  /* The write is pure: nothing is selected and nothing starts on its own. */
  assert(!queue.has_current_index);
  assert(h2_gizclaw_player_get_status(service, &local) == H2_PAL_OK);
  assert(!local.has_current_index && !strcmp(local.state, "stopped") &&
         local.playlist_length == 2);
  /* A URL the RPC would refuse is refused here too, and changes nothing. */
  const uint32_t local_revision = queue.playlist_revision;
  entries[1].url = device_span("http://example.test/plain.ogg");
  assert(h2_gizclaw_player_playlist_set(service, entries, 2) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(queue.item_count == 2 && queue.playlist_revision == local_revision);
  assert(!strcmp(queue.items[1].title, "Local 1"));
  entries[1].url = device_span("https://example.test/local1.ogg");
  /* Above the ceiling can never fit, so it is a caller mistake, not BUSY. */
  for (unsigned i = 0; i <= H2_GIZCLAW_PLAYER_PLAYLIST_MAX_ITEMS; ++i)
    entries[i].url = device_span("https://example.test/bulk.ogg");
  assert(h2_gizclaw_player_playlist_set(
             service, entries, H2_GIZCLAW_PLAYER_PLAYLIST_MAX_ITEMS + 1) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(queue.item_count == 2 && queue.playlist_revision == local_revision);
  /* Exactly the ceiling is accepted, and an empty write clears the queue. */
  assert(h2_gizclaw_player_playlist_set(service, entries,
                                        H2_GIZCLAW_PLAYER_PLAYLIST_MAX_ITEMS) ==
         H2_PAL_OK);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(queue.item_count == H2_GIZCLAW_PLAYER_PLAYLIST_MAX_ITEMS);
  assert(h2_gizclaw_player_playlist_set(service, entries, 0) == H2_PAL_OK);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(queue.item_count == 0 && !queue.has_current_index);
  assert(h2_gizclaw_player_play_index(service, 0) == H2_PAL_ERR_INVALID_ARG);
  /* The device picks the repeat mode through the same three values, so the
   * library keeps owning end-of-track advance. */
  assert(h2_gizclaw_player_repeat_set(service, device_span("all")) ==
         H2_PAL_OK);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(!strcmp(queue.repeat, "all"));
  assert(h2_gizclaw_player_repeat_set(service, device_span("one")) ==
         H2_PAL_OK);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(!strcmp(queue.repeat, "one"));
  /* Anything else leaves the mode exactly as the last accepted value. */
  assert(h2_gizclaw_player_repeat_set(service, device_span("mix")) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_repeat_set(service, device_span("random")) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_repeat_set(service, (h2_gizclaw_str_t){0}) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(!strcmp(queue.repeat, "one"));
  assert(h2_gizclaw_player_repeat_set(service, device_span("off")) ==
         H2_PAL_OK);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(!strcmp(queue.repeat, "off"));
  /* Restore the pushed album locally: the device write must land the same
   * four items the server pushed, which the rest of this case relies on. */
  memset(entries, 0, sizeof(entries));
  for (unsigned i = 0; i < 3; ++i) {
    entries[i].url = device_span("https://example.test/track.ogg");
    entries[i].title = device_span(i == 0   ? "Track 0"
                                   : i == 1 ? "Track 1"
                                            : "Track 2");
  }
  entries[3].url = device_span("https://example.test/bonus.ogg");
  entries[3].title = device_span("Bonus");
  assert(h2_gizclaw_player_playlist_set(service, entries, 4) == H2_PAL_OK);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(queue.item_count == 4 && !strcmp(queue.items[3].title, "Bonus"));
  /* Past the end is rejected before anything is touched. */
  assert(h2_gizclaw_player_play_index(service, 4) == H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_get_status(service, &local) == H2_PAL_OK);
  assert(!local.has_current_index && !strcmp(local.state, "stopped"));
  assert(h2_gizclaw_player_play_index(service, 1) == H2_PAL_OK);
  assert(h2_gizclaw_player_get_status(service, &local) == H2_PAL_OK);
  assert(local.has_current_index && local.current_index == 1 &&
         local.playlist_length == 4);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(queue.has_current_index && queue.current_index == 1);
  for (unsigned i = 0; i < 3000 && !h2_atomic_load(&state.downloading); ++i)
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  assert(h2_atomic_load(&state.downloading));
  /* Rejecting a bad index must not disturb the track already selected. */
  assert(h2_gizclaw_player_play_index(service, 9) == H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(queue.has_current_index && queue.current_index == 1 &&
         queue.item_count == 4);
  /* Nor may a rejected local write: the playlist and the playing track both
   * survive a request that never passes validation. */
  const uint32_t playing_revision = queue.playlist_revision;
  assert(h2_gizclaw_player_playlist_set(
             service, entries, H2_GIZCLAW_PLAYER_PLAYLIST_MAX_ITEMS + 1) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(queue.item_count == 4 && queue.playlist_revision == playing_revision);
  assert(queue.has_current_index && queue.current_index == 1);
  assert(h2_atomic_load(&state.downloading));
  assert(h2_gizclaw_player_stop(service) == H2_PAL_OK);
  for (unsigned i = 0; i < 3000; ++i) {
    if (!strcmp(device_player_status(service).state, "stopped")) break;
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  assert(!strcmp(device_player_status(service).state, "stopped"));
  h2_atomic_store(&state.downloading, false);
  assert(device_call(service, H2_GIZCLAW_TOOL_AUDIOPLAYER_PLAY,
                     gizclaw_rpc_v1_ClientDeviceAudioPlayerPlayRequest_fields,
                     &play, &response) == 0);
  assert(response.on_complete);
  response.on_complete(response.complete_user, H2_PAL_OK);
  for (unsigned i = 0; i < 3000 && !h2_atomic_load(&state.downloading); ++i)
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  assert(h2_atomic_load(&state.downloading));
  gizclaw_rpc_v1_ClientDeviceAudioPlayerStopRequest stop = {0};
  assert(device_call(service, H2_GIZCLAW_TOOL_AUDIOPLAYER_STOP,
                     gizclaw_rpc_v1_ClientDeviceAudioPlayerStopRequest_fields,
                     &stop, &response) == 0);
  assert(!strcmp(device_player_status(service).state, "stopped"));
  /* With a product request_reboot hook and no power PAL at all, reboot is
   * still supported; the hook receives the requested delay after the
   * response and nothing else runs. */
  gizclaw_rpc_v1_ClientDeviceRebootRequest reboot = {.has_delay_ms = true,
                                                     .delay_ms = 1500};
  assert(device_call(service, H2_GIZCLAW_TOOL_DEVICE_REBOOT,
                     gizclaw_rpc_v1_ClientDeviceRebootRequest_fields, &reboot,
                     &response) == 0);
  assert(response.on_complete && h2_atomic_load(&state.reboots) == 0);
  response.on_complete(response.complete_user, H2_PAL_ERR_CLOSED);
  assert(h2_atomic_load(&state.reboots) == 0);
  assert(h2_atomic_load(&state.reboot_requests) == 0);
  assert(device_call(service, H2_GIZCLAW_TOOL_DEVICE_REBOOT,
                     gizclaw_rpc_v1_ClientDeviceRebootRequest_fields, &reboot,
                     &response) == 0);
  response.on_complete(response.complete_user, H2_PAL_OK);
  wait_for_count(&state.reboot_requests, 1);
  assert(state.reboot_request_delay_ms == 1500u);
  assert(h2_atomic_load(&state.reboots) == 0);
  /* Without the hook the legacy path keeps the delay on the worker and then
   * calls the power PAL. */
  const h2_gizclaw_vtable_t no_hook = {.resolve_sound_url =
                                           device_resolve_sound};
  /* The hook counter increments before the worker clears the action, so
   * retry until the device reports quiescence. */
  {
    h2_pal_result_t swap_rc = H2_PAL_ERR_BUSY;
    for (unsigned i = 0; i < 3000 && swap_rc == H2_PAL_ERR_BUSY; ++i) {
      swap_rc =
          h2_gizclaw_device_set_product_internal(service, &no_hook, &power);
      if (swap_rc == H2_PAL_ERR_BUSY)
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
    }
    assert(swap_rc == H2_PAL_OK);
  }
  reboot.delay_ms = 300;
  assert(device_call(service, H2_GIZCLAW_TOOL_DEVICE_REBOOT,
                     gizclaw_rpc_v1_ClientDeviceRebootRequest_fields, &reboot,
                     &response) == 0);
  /* An accepted action makes the device non-quiescent for the helper. */
  assert(h2_gizclaw_device_set_product_internal(service, &no_hook, &power) ==
         H2_PAL_ERR_BUSY);
  state.reboot_at_ms = 0u;
  response.on_complete(response.complete_user, H2_PAL_OK);
  /* The delay starts at completion: nothing may have rebooted yet, and the
   * baseline is sampled after completion so earlier time cannot count. The
   * worker may have observed completion a few ms before this sample, hence
   * the small tolerance; the fake power PAL records the reboot time. */
  assert(h2_atomic_load(&state.reboots) == 0);
  uint64_t completed_ms = 0u;
  assert(h2_pal_time_get_monotonic_ms(h2_desktop_platform_time_api(),
                                      &completed_ms) == H2_PAL_OK);
  wait_for_count(&state.reboots, 1);
  assert((int64_t)(state.reboot_at_ms - completed_ms) >= 250);
  assert(h2_atomic_load(&state.reboot_requests) == 1);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  /* A stopping/stopped Service still answers the snapshot from its own
   * state, but refuses to start anything; a UI can keep the list on screen. */
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(queue.item_count == 4 && !strcmp(queue.items[3].title, "Bonus"));
  assert(h2_gizclaw_player_play_index(service, 0) == H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_player_play_index(service, 4) == H2_PAL_ERR_INVALID_ARG);
  /* A write once the Service is down is refused and leaves the list alone. */
  assert(h2_gizclaw_player_playlist_set(service, entries, 2) ==
         H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_player_playlist_set(service, entries, 0) ==
         H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_player_repeat_set(service, device_span("all")) ==
         H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_player_repeat_set(service, device_span("mix")) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_playlist_snapshot(service, &queue) == H2_PAL_OK);
  assert(queue.item_count == 4 && !strcmp(queue.repeat, "off"));
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_test_set_telemetry_send(NULL, NULL);
  h2_runtime_deinit(runtime);
}

/* Playback speaker ownership: a product that shares the speaker with other
 * audio counts every library playback as one user. The fake counts users the
 * way a product reference count would and records the count seen by each PCM
 * write, so a write outside an acquired window is visible. */
typedef struct speaker_test_state {
  fixture_t fixture;
  h2_atomic_uint_t acquires, releases, starts, stops, writes, closes, tracks;
  h2_atomic_uint_t unheld_writes, pad_errors, http_calls;
  h2_atomic_int_t users;
  h2_atomic_bool_t block_writes;
  h2_pal_result_t acquire_result;
  uint32_t last_frame_bytes;
  h2_pal_audio_track_t track;
} speaker_test_state_t;

static void speaker_test_state_atomics_init(speaker_test_state_t* value) {
  assert(h2_atomic_uint_init(&value->acquires, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->releases, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->starts, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->stops, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->writes, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->closes, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->tracks, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->unheld_writes, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->pad_errors, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->http_calls, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_int_init(&value->users, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->block_writes, 0) == H2_ATOMIC_OK);
}

static int speaker_audio_info(void* user, h2_audio_info_t* out) {
  (void)user;
  /* 10 ms frames: fine enough to observe duration_ms truncation. */
  *out = (h2_audio_info_t){
      .available = 1,
      .playback_supported = 1,
      .playback_format = {.sample_rate_hz = 16000,
                          .frame_samples_per_channel = 160,
                          .channels = 1,
                          .sample_format = H2_AUDIO_SAMPLE_S16LE}};
  return H2_PAL_OK;
}
static int speaker_start(void* user) {
  h2_atomic_fetch_add(&((speaker_test_state_t*)user)->starts, 1u);
  return H2_PAL_OK;
}
static int speaker_stop(void* user) {
  h2_atomic_fetch_add(&((speaker_test_state_t*)user)->stops, 1u);
  return H2_PAL_OK;
}
static int speaker_pcm_write(h2_pal_audio_track_t* track,
                             const h2_audio_frame_t* frame,
                             uint32_t timeout_ms) {
  (void)timeout_ms;
  speaker_test_state_t* state = track->user;
  if (h2_atomic_load(&state->block_writes)) return H2_PAL_ERR_WOULD_BLOCK;
  assert(frame->bytes == 320u && frame->samples_per_channel == 160u);
  if (h2_atomic_load(&state->acquires) > 0u &&
      h2_atomic_load(&state->users) != 1)
    h2_atomic_fetch_add(&state->unheld_writes, 1u);
  h2_atomic_fetch_add(&state->writes, 1u);
  return H2_PAL_OK;
}
static int speaker_pcm_drain(h2_pal_audio_track_t* track, uint32_t timeout_ms) {
  (void)track;
  (void)timeout_ms;
  return H2_PAL_OK;
}
static int speaker_pcm_close(h2_pal_audio_track_t* track) {
  speaker_test_state_t* state = track->user;
  /* The release must follow the close: the track is still a speaker user. */
  if (h2_atomic_load(&state->acquires) > 0u &&
      h2_atomic_load(&state->users) != 1)
    h2_atomic_fetch_add(&state->unheld_writes, 1u);
  h2_atomic_fetch_add(&state->closes, 1u);
  return H2_PAL_OK;
}
static int speaker_track_create(void* user,
                                const h2_audio_track_config_t* config,
                                h2_pal_audio_track_t** out) {
  (void)config;
  speaker_test_state_t* state = user;
  h2_atomic_fetch_add(&state->tracks, 1u);
  state->track = (h2_pal_audio_track_t){.user = state,
                                        .write = speaker_pcm_write,
                                        .drain = speaker_pcm_drain,
                                        .close = speaker_pcm_close};
  *out = &state->track;
  return H2_PAL_OK;
}
static int speaker_http(void* user, const h2_pal_http_request_t* request,
                        h2_pal_http_response_t* response) {
  speaker_test_state_t* state = user;
  h2_atomic_fetch_add(&state->http_calls, 1u);
  response->status_code = 200;
  response->content_length = (int64_t)state->fixture.len;
  return request->read_cb(request->user, request, state->fixture.bytes,
                          state->fixture.len, state->fixture.len, 0u);
}
static h2_pal_result_t speaker_acquire(void* user) {
  speaker_test_state_t* state = user;
  h2_atomic_fetch_add(&state->acquires, 1u);
  if (state->acquire_result != H2_PAL_OK) return state->acquire_result;
  h2_atomic_fetch_add(&state->users, 1);
  return H2_PAL_OK;
}
static h2_pal_result_t speaker_release(void* user) {
  speaker_test_state_t* state = user;
  const h2_pal_result_t rc = h2_atomic_fetch_sub(&state->users, 1) > 0
                                 ? H2_PAL_OK
                                 : H2_PAL_ERR_INVALID_STATE;
  /* Waiters treat releases as completion, including the user-count update. */
  h2_atomic_fetch_add(&state->releases, 1u);
  return rc;
}
static h2_pal_result_t speaker_resolve_sound(void* user, const char* name,
                                             char* out_url, size_t capacity) {
  (void)user;
  assert(strcmp(name, "find") == 0);
  (void)snprintf(out_url, capacity, "https://example.test/find.ogg");
  return H2_PAL_OK;
}
static h2_gizclaw_service_t* speaker_service(
    test_env_t* env, speaker_test_state_t* state,
    const h2_pal_audio_api_t* audio, const h2_pal_http_api_t* http,
    const h2_gizclaw_vtable_t* vtable) {
  h2_gizclaw_service_t* service = create_profile_service(env);
  service->client_config.audio = audio;
  service->client_config.http = http;
  service->client_config.user = state;
  service->client_config.vtable = vtable;
  assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
  h2_gizclaw_test_set_telemetry_send(device_telemetry, NULL);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  return service;
}
static void speaker_fixture(speaker_test_state_t* state) {
  /* Three 20 ms packets: 60 ms, 1920 bytes, six 10 ms frames. */
  make_packet(&state->fixture, 1);
  headers(&state->fixture, 321, 1, 0, 0);
  packet_page(&state->fixture, 0, 960, 321, 2, state->fixture.packet,
              state->fixture.packet_len);
  packet_page(&state->fixture, 0, 1920, 321, 3, state->fixture.packet,
              state->fixture.packet_len);
  packet_page(&state->fixture, 4, 2880, 321, 4, state->fixture.packet,
              state->fixture.packet_len);
}
static void speaker_wait_player(h2_gizclaw_service_t* service,
                                const char* state_name) {
  h2_gizclaw_player_status_t local = {0};
  for (unsigned i = 0; i < 5000u; ++i) {
    assert(h2_gizclaw_player_get_status(service, &local) == H2_PAL_OK);
    if (strcmp(local.state, state_name) == 0) return;
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  assert(!"player did not reach the expected state");
}
static void speaker_play_sound(h2_gizclaw_service_t* service,
                               speaker_test_state_t* state, int64_t duration_ms,
                               unsigned expected_releases) {
  gizclaw_rpc_v1_ClientDeviceSoundPlayRequest sound = {0};
  strcpy(sound.sound, "find");
  sound.has_duration_ms = duration_ms > 0;
  sound.duration_ms = duration_ms;
  h2_gizclaw_rpc_provider_response_t response;
  assert(device_call(service, H2_GIZCLAW_TOOL_SOUND_PLAY,
                     gizclaw_rpc_v1_ClientDeviceSoundPlayRequest_fields, &sound,
                     &response) == 0);
  assert(response.on_complete != NULL);
  response.on_complete(response.complete_user, H2_PAL_OK);
  wait_for_count(&state->closes, expected_releases);
  /* The worker still holds the action reservation after the close and the
   * release (decoder teardown and download join follow), and any action
   * issued before it clears is refused BUSY. Wait for the action itself. */
  for (unsigned i = 0; h2_gizclaw_device_action_pending_internal(service);
       ++i) {
    assert(i < 5000u && "sound action did not finish");
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
}

static void test_device_playback_speaker_hooks(void) {
  static speaker_test_state_t state;
  memset(&state, 0, sizeof(state));
  speaker_test_state_atomics_init(&state);
  speaker_fixture(&state);
  const h2_pal_audio_vtable_t audio_vtable = {
      .get_info = speaker_audio_info,
      .start_speaker = speaker_start,
      .stop_speaker = speaker_stop,
      .create_track = speaker_track_create};
  const h2_pal_audio_api_t audio = {.user = &state, .vtable = &audio_vtable};
  const h2_pal_http_vtable_t http_vtable = {.request = speaker_http};
  const h2_pal_http_api_t http = {.user = &state, .vtable = &http_vtable};
  const h2_gizclaw_vtable_t hooks = {.resolve_sound_url = speaker_resolve_sound,
                                     .speaker_acquire = speaker_acquire,
                                     .speaker_release = speaker_release};
  test_env_t env;
  h2_gizclaw_service_t* service =
      speaker_service(&env, &state, &audio, &http, &hooks);

  /* A whole track: one acquire before the track, one release after close,
   * and the library never switches the shared speaker itself. */
  const char* url = "https://example.test/song.ogg";
  assert(h2_gizclaw_player_play(
             service, (h2_gizclaw_str_t){url, strlen(url)}) == H2_PAL_OK);
  speaker_wait_player(service, "ended");
  wait_for_count(&state.releases, 1u);
  assert(h2_atomic_load(&state.acquires) == 1u &&
         h2_atomic_load(&state.releases) == 1u);
  assert(h2_atomic_load(&state.users) == 0 &&
         h2_atomic_load(&state.unheld_writes) == 0u);
  assert(h2_atomic_load(&state.writes) == 6u &&
         h2_atomic_load(&state.closes) == 1u);
  assert(h2_atomic_load(&state.starts) == 0u &&
         h2_atomic_load(&state.stops) == 0u);

  /* duration_ms truncates to exactly its PCM: 30 ms is three full frames;
   * 45 ms is four frames plus one zero-padded half frame. A longer limit
   * than the sound plays the whole sound once. */
  h2_atomic_store(&state.writes, 0u);
  speaker_play_sound(service, &state, 30, 2u);
  wait_for_count(&state.releases, 2u);
  assert(h2_atomic_load(&state.writes) == 3u);
  h2_atomic_store(&state.writes, 0u);
  speaker_play_sound(service, &state, 45, 3u);
  wait_for_count(&state.releases, 3u);
  assert(h2_atomic_load(&state.writes) == 5u);
  h2_atomic_store(&state.writes, 0u);
  speaker_play_sound(service, &state, 60000, 4u);
  wait_for_count(&state.releases, 4u);
  assert(h2_atomic_load(&state.writes) == 6u);
  assert(h2_atomic_load(&state.acquires) == 4u &&
         h2_atomic_load(&state.users) == 0);

  /* Stop while the track is blocked: the release still happens exactly once
   * after the close, so another user's count is never left inflated. */
  h2_atomic_store(&state.block_writes, true);
  assert(h2_gizclaw_player_play(
             service, (h2_gizclaw_str_t){url, strlen(url)}) == H2_PAL_OK);
  wait_for_count(&state.acquires, 5u);
  assert(h2_gizclaw_player_stop(service) == H2_PAL_OK);
  wait_for_count(&state.releases, 5u);
  assert(h2_atomic_load(&state.closes) == 5u &&
         h2_atomic_load(&state.users) == 0);
  h2_atomic_store(&state.block_writes, false);

  /* A refused acquire opens no track and releases nothing. */
  state.acquire_result = H2_PAL_ERR_BUSY;
  assert(h2_gizclaw_player_play(
             service, (h2_gizclaw_str_t){url, strlen(url)}) == H2_PAL_OK);
  speaker_wait_player(service, "error");
  assert(h2_atomic_load(&state.acquires) == 6u &&
         h2_atomic_load(&state.releases) == 5u);
  assert(h2_atomic_load(&state.tracks) == 5u &&
         h2_atomic_load(&state.users) == 0);
  assert(h2_atomic_load(&state.starts) == 0u &&
         h2_atomic_load(&state.stops) == 0u);
  assert(h2_atomic_load(&state.unheld_writes) == 0u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);

  /* Without hooks the previous contract is unchanged: the library starts
   * the speaker and leaves it on. */
  memset(&state, 0, sizeof(state));
  speaker_test_state_atomics_init(&state);
  speaker_fixture(&state);
  const h2_gizclaw_vtable_t no_hooks = {.resolve_sound_url =
                                            speaker_resolve_sound};
  service = speaker_service(&env, &state, &audio, &http, &no_hooks);
  speaker_play_sound(service, &state, 30, 1u);
  assert(h2_atomic_load(&state.writes) == 3u);
  assert(h2_atomic_load(&state.starts) == 1u &&
         h2_atomic_load(&state.stops) == 0u);
  assert(h2_atomic_load(&state.acquires) == 0u &&
         h2_atomic_load(&state.releases) == 0u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_test_set_telemetry_send(NULL, NULL);

  /* Half a pair would leak or underflow the product count: refuse it. */
  const h2_gizclaw_vtable_t acquire_only = {.speaker_acquire = speaker_acquire};
  const h2_gizclaw_vtable_t release_only = {.speaker_release = speaker_release};
  const h2_gizclaw_vtable_t* unpaired[] = {&acquire_only, &release_only};
  for (size_t i = 0; i < 2u; ++i) {
    service = create_profile_service(&env);
    service->client_config.audio = &audio;
    service->client_config.vtable = unpaired[i];
    assert(h2_gizclaw_device_init_internal(service) == H2_PAL_ERR_INVALID_ARG);
    assert(service->device == NULL);
    service->client_config.vtable = &hooks;
    assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
    assert(h2_gizclaw_device_set_product_internal(service, unpaired[i], NULL) ==
           H2_PAL_ERR_INVALID_ARG);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

/* Timed start. A fake HTTP server that answers Range the way a static file
 * server does (or deliberately does not), over a 30 s low-bitrate stream so
 * a byte-rate estimate can land anywhere in it. */
enum {
  SEEK_SERVER_RANGE,    /* 206 with Content-Range for every Range. */
  SEEK_SERVER_IGNORE,   /* 200 whole body, no Content-Range. */
  SEEK_SERVER_MISPLACE, /* Probe honoured; the seek names the wrong bytes. */
  SEEK_SERVER_NOT_206,  /* Probe honoured; the seek answers 200 whole body. */
  SEEK_SERVER_RETOTAL,  /* Probe honoured; the seek names another length. */
};
typedef struct seek_test_state {
  fixture_t fixture;
  /* Served instead of the Ogg fixture when set. */
  const uint8_t* body;
  size_t body_len;
  size_t header_len;
  uint64_t plain16; /* 16 kHz samples a start-from-zero playback emits. */
  unsigned server;
  h2_atomic_uint_t calls, writes;
  char ranges[8][48];
  /* Rate tests: at write number switch_at the rate becomes switch_rate from
   * the worker's own thread, and every write checks the reported position
   * never moves back. */
  h2_gizclaw_service_t* service;
  unsigned switch_at;
  uint32_t switch_rate;
  uint64_t last_position;
  bool position_regressed;
} seek_test_state_t;

static void seek_test_state_atomics_init(seek_test_state_t* value) {
  assert(h2_atomic_uint_init(&value->calls, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->writes, 0) == H2_ATOMIC_OK);
}

static int seek_audio_info(void* user, h2_audio_info_t* out) {
  (void)user;
  *out = (h2_audio_info_t){
      .available = 1,
      .playback_supported = 1,
      .playback_format = {.sample_rate_hz = 16000,
                          .frame_samples_per_channel = 160,
                          .channels = 1,
                          .sample_format = H2_AUDIO_SAMPLE_S16LE}};
  return H2_PAL_OK;
}
static int seek_speaker(void* user) {
  (void)user;
  return H2_PAL_OK;
}
static int seek_pcm_write(h2_pal_audio_track_t* track,
                          const h2_audio_frame_t* frame, uint32_t timeout_ms) {
  (void)timeout_ms;
  assert(frame->bytes == 320u);
  seek_test_state_t* state = track->user;
  const unsigned writes = h2_atomic_fetch_add(&state->writes, 1u) + 1u;
  if (state->service) {
    if (state->switch_at && writes == state->switch_at)
      assert(h2_gizclaw_player_rate_set(state->service, state->switch_rate) ==
             H2_PAL_OK);
    h2_gizclaw_player_status_t status;
    assert(h2_gizclaw_player_get_status(state->service, &status) == H2_PAL_OK);
    if (status.position_ms < state->last_position)
      state->position_regressed = true;
    state->last_position = status.position_ms;
  }
  return H2_PAL_OK;
}
static int seek_pcm_drain(h2_pal_audio_track_t* track, uint32_t timeout_ms) {
  (void)track;
  (void)timeout_ms;
  return H2_PAL_OK;
}
static int seek_pcm_close(h2_pal_audio_track_t* track) {
  (void)track;
  return H2_PAL_OK;
}
static h2_pal_audio_track_t s_seek_track;
static int seek_track_create(void* user, const h2_audio_track_config_t* config,
                             h2_pal_audio_track_t** out) {
  (void)config;
  s_seek_track = (h2_pal_audio_track_t){.user = user,
                                        .write = seek_pcm_write,
                                        .drain = seek_pcm_drain,
                                        .close = seek_pcm_close};
  *out = &s_seek_track;
  return H2_PAL_OK;
}
/* Deliver [first, first + len) in small chunks so cancellation and ring
 * backpressure are exercised; a cancelled request stops mid-body. */
static int seek_body(const h2_pal_http_request_t* request, const uint8_t* data,
                     size_t len) {
  for (size_t offset = 0; offset < len;) {
    size_t chunk = len - offset < 700u ? len - offset : 700u;
    int rc = request->read_cb(request->user, request, data + offset, chunk,
                              offset + chunk, len - offset - chunk);
    if (rc != H2_PAL_OK) return rc;
    offset += chunk;
  }
  return H2_PAL_OK;
}
static int seek_http(void* user, const h2_pal_http_request_t* request,
                     h2_pal_http_response_t* response) {
  seek_test_state_t* state = user;
  const unsigned call = h2_atomic_fetch_add(&state->calls, 1u);
  assert(call < 8u);
  const uint8_t* bytes = state->body ? state->body : state->fixture.bytes;
  const size_t total = state->body ? state->body_len : state->fixture.len;
  unsigned long long first = 0, last = total - 1;
  bool ranged = false;
  for (size_t i = 0; i < request->header_count; ++i) {
    const h2_pal_http_header_t* h = &request->headers[i];
    if (h->name.len == 5 && !memcmp(h->name.data, "Range", 5)) {
      assert(h->value.len < sizeof(state->ranges[call]));
      memcpy(state->ranges[call], h->value.data, h->value.len);
      state->ranges[call][h->value.len] = 0;
      ranged = true;
      char* end = NULL;
      assert(!strncmp(state->ranges[call], "bytes=", 6));
      first = strtoull(state->ranges[call] + 6, &end, 10);
      assert(*end == '-');
      if (end[1]) last = strtoull(end + 1, NULL, 10);
      if (last > total - 1) last = total - 1;
    }
  }
  const bool partial = ranged && state->server != SEEK_SERVER_IGNORE &&
                       !(state->server == SEEK_SERVER_NOT_206 && call > 0);
  if (!partial) {
    response->status_code = 200;
    response->content_length = (int64_t)total;
    return seek_body(request, bytes, total);
  }
  assert(first <= last);
  char value[64];
  const unsigned long long named =
      state->server == SEEK_SERVER_MISPLACE && call > 0 ? first + 1 : first;
  const size_t length =
      state->server == SEEK_SERVER_RETOTAL && call > 0 ? total + 1u : total;
  (void)snprintf(
      value, sizeof(value), "bytes %llu-%llu/%zu", named,
      state->server == SEEK_SERVER_RETOTAL && call > 0 ? last + 1u : last,
      length);
  int rc = h2_pal_http_deliver_response_header(request, "Content-Range", 13,
                                               value, strlen(value));
  if (rc != H2_PAL_OK) return rc;
  response->status_code = 206;
  response->content_length = (int64_t)(last - first + 1);
  return seek_body(request, bytes + first, last - first + 1);
}
/* 1500 × 20 ms at 6 kbit/s, ten packets per page, pre-skip 312. */
static void seek_fixture_build(seek_test_state_t* state) {
  fixture_t* f = &state->fixture;
  int rc;
  OpusEncoder* encoder =
      opus_encoder_create(16000, 1, OPUS_APPLICATION_AUDIO, &rc);
  assert(encoder && rc == OPUS_OK);
  assert(opus_encoder_ctl(encoder, OPUS_SET_BITRATE(6000)) == OPUS_OK);
  assert(opus_encoder_ctl(encoder, OPUS_SET_VBR(0)) == OPUS_OK);
  opus_int16 samples[320];
  for (unsigned i = 0; i < 320; ++i)
    samples[i] = (opus_int16)((int)(i % 32) * 1000 - 16000);
  int len = opus_encode(encoder, samples, 320, f->packet, sizeof(f->packet));
  assert(len > 0 && len < 255);
  f->packet_len = (size_t)len;
  opus_encoder_destroy(encoder);
  headers(f, 55, 1, 312, 0);
  state->header_len = paginate(f, 55, 1500, (size_t)len * 10u, 0);
  /* 1440000 samples less the pre-skip, on the 16 kHz grid. */
  state->plain16 = 1440000u / 3u - (312u + 2u) / 3u;
}
static h2_gizclaw_service_t* seek_service(test_env_t* env,
                                          const h2_pal_audio_api_t* audio,
                                          const h2_pal_http_api_t* http) {
  h2_gizclaw_service_t* service = create_profile_service(env);
  service->client_config.audio = audio;
  service->client_config.http = http;
  service->client_config.audio_buffer_bytes = 4096;
  assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
  h2_gizclaw_test_set_telemetry_send(device_telemetry, NULL);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  return service;
}
/* Play item 0 from start_ms and wait for it to end. Returns the frames
 * written; the status must end with the item's real length. */
static unsigned seek_play(h2_gizclaw_service_t* service,
                          seek_test_state_t* state, uint64_t duration_ms,
                          uint64_t start_ms, uint64_t buffering_position) {
  h2_gizclaw_player_playlist_entry_t entry = {
      .url = device_span("https://example.test/episode.ogg"),
      .duration_ms = duration_ms};
  assert(h2_gizclaw_player_playlist_set(service, &entry, 1) == H2_PAL_OK);
  h2_atomic_store(&state->calls, 0u);
  h2_atomic_store(&state->writes, 0u);
  memset(state->ranges, 0, sizeof(state->ranges));
  state->last_position = 0;
  state->position_regressed = false;
  assert(h2_gizclaw_player_play_index_at(service, 0, start_ms) == H2_PAL_OK);
  h2_gizclaw_player_status_t status;
  assert(h2_gizclaw_player_get_status(service, &status) == H2_PAL_OK);
  assert(!strcmp(status.state, "buffering"));
  assert(status.position_ms == buffering_position);
  speaker_wait_player(service, "ended");
  assert(h2_gizclaw_player_get_status(service, &status) == H2_PAL_OK);
  assert(status.has_duration_ms && status.duration_ms == state->plain16 / 16u);
  assert(status.position_ms == status.duration_ms);
  return h2_atomic_load(&state->writes);
}
/* An arena can admit the initial ring but refuse its replacement even
 * after it was freed. Exercise real probe/range/fallback playback under
 * that constraint; keeping the same producer-owned storage avoids it. */
typedef struct seek_ring_memory {
  pthread_mutex_t mutex;
  unsigned ring_attempts, live;
  void* ring;
  void* owned[1024];
} seek_ring_memory_t;
static void* seek_ring_alloc(void* user, size_t bytes) {
  seek_ring_memory_t* memory = user;
  pthread_mutex_lock(&memory->mutex);
  if (bytes == 262144u && ++memory->ring_attempts > 1u) {
    pthread_mutex_unlock(&memory->mutex);
    return NULL;
  }
  void* p = malloc(bytes);
  if (p) {
    size_t slot = 0u;
    while (slot < 1024u && memory->owned[slot]) ++slot;
    assert(slot < 1024u);
    memory->owned[slot] = p;
    ++memory->live;
    if (bytes == 262144u) memory->ring = p;
  }
  pthread_mutex_unlock(&memory->mutex);
  return p;
}
static void seek_ring_free(void* user, void* p) {
  if (!p) return;
  seek_ring_memory_t* memory = user;
  pthread_mutex_lock(&memory->mutex);
  /* Protocol fixtures also deliver malloc-owned response payloads directly.
   * Only charge storage actually obtained through this allocator. */
  for (size_t slot = 0u; slot < 1024u; ++slot) {
    if (memory->owned[slot] != p) continue;
    memory->owned[slot] = NULL;
    assert(memory->live > 0u);
    --memory->live;
    break;
  }
  if (memory->ring == p) memory->ring = NULL;
  free(p);
  pthread_mutex_unlock(&memory->mutex);
}
static void* seek_ring_realloc(void* user, void* p, size_t bytes) {
  if (!p) return seek_ring_alloc(user, bytes);
  if (!bytes) {
    seek_ring_free(user, p);
    return NULL;
  }
  seek_ring_memory_t* memory = user;
  pthread_mutex_lock(&memory->mutex);
  assert(p != memory->ring); /* Ring capacity is fixed for the playback. */
  size_t slot = 0u;
  while (slot < 1024u && memory->owned[slot] != p) ++slot;
  void* next = realloc(p, bytes);
  if (next) {
    if (slot == 1024u) {
      slot = 0u;
      while (slot < 1024u && memory->owned[slot]) ++slot;
      assert(slot < 1024u);
      ++memory->live;
    }
    memory->owned[slot] = next;
  }
  pthread_mutex_unlock(&memory->mutex);
  return next;
}

/* Frames a playback starting at output sample origin16 writes. */
static unsigned seek_frames(const seek_test_state_t* state, uint64_t origin16) {
  return (unsigned)((state->plain16 - origin16 + 159u) / 160u);
}
static uint64_t seek_offset(const seek_test_state_t* state, uint64_t start_ms,
                            uint64_t duration_ms) {
  const uint64_t aim = start_ms > 5000u ? start_ms - 5000u : 0u;
  return state->header_len +
         (uint64_t)((double)(state->fixture.len - state->header_len) *
                    (double)aim / (double)duration_ms);
}

static void test_device_player_timed_start(void) {
  static seek_test_state_t state;
  memset(&state, 0, sizeof(state));
  seek_test_state_atomics_init(&state);
  seek_fixture_build(&state);
  const h2_pal_audio_vtable_t audio_vtable = {
      .get_info = seek_audio_info,
      .start_speaker = seek_speaker,
      .create_track = seek_track_create};
  const h2_pal_audio_api_t audio = {.user = &state, .vtable = &audio_vtable};
  const h2_pal_http_vtable_t http_vtable = {.request = seek_http};
  const h2_pal_http_api_t http = {.user = &state, .vtable = &http_vtable};
  test_env_t env;
  h2_gizclaw_service_t* service = seek_service(&env, &audio, &http);
  char expected[48];

  /* 206: a probe, then one ranged request from 5 s before the start by byte
   * rate. The landing page is earlier, so the decoder skips to exactly
   * 20 s; every later sample is written and the end is the real length. */
  assert(seek_play(service, &state, 30000, 20000, 20000) ==
         seek_frames(&state, 20000u * 16u));
  assert(h2_atomic_load(&state.calls) == 2u);
  assert(!strcmp(state.ranges[0], "bytes=0-"));
  (void)snprintf(expected, sizeof(expected), "bytes=%llu-",
                 (unsigned long long)seek_offset(&state, 20000, 30000));
  assert(!strcmp(state.ranges[1], expected));
  /* The same 206 path with the estimate after the start (a claimed length
   * shorter than the file aims 10 s into 17 s, i.e. about 17.6 s of this
   * 30 s file): it lands on the next whole page after the byte and reports
   * that page's granule start plus the 80 ms pre-roll, not the requested
   * 15 s. Pages hold ten 20 ms packets, so page k starts at granule 9600 k. */
  const uint64_t page_bytes = 27u + 10u + 10u * state.fixture.packet_len;
  const uint64_t late = seek_offset(&state, 15000, 17000) - state.header_len;
  const uint64_t page = (late + page_bytes - 1u) / page_bytes;
  assert(page * 200u > 15000u);
  assert(seek_play(service, &state, 17000, 15000, 15000) ==
         seek_frames(&state, 9600u * page / 3u - 104u + 1280u));
  assert(h2_atomic_load(&state.calls) == 2u);

  /* start_ms 0 is play_index: one plain GET, no Range. */
  assert(seek_play(service, &state, 30000, 0, 0) == seek_frames(&state, 0));
  assert(h2_atomic_load(&state.calls) == 1u && !state.ranges[0][0]);
  /* Unknown length: plays from 0 and says so. */
  assert(seek_play(service, &state, 0, 20000, 0) == seek_frames(&state, 0));
  assert(h2_atomic_load(&state.calls) == 1u && !state.ranges[0][0]);

  /* Server ignores Range: the 200 body is read once and skipped through. */
  state.server = SEEK_SERVER_IGNORE;
  assert(seek_play(service, &state, 30000, 20000, 20000) ==
         seek_frames(&state, 20000u * 16u));
  assert(h2_atomic_load(&state.calls) == 1u);
  assert(!strcmp(state.ranges[0], "bytes=0-"));

  /* A seek response for other bytes, a 200 to the ranged seek, or a slice
   * of a file whose length differs from the probe's (replaced in between)
   * is refused at its first byte; one plain GET then skips to the start. */
  const unsigned bad[] = {SEEK_SERVER_MISPLACE, SEEK_SERVER_NOT_206,
                          SEEK_SERVER_RETOTAL};
  for (size_t i = 0; i < 3u; ++i) {
    state.server = bad[i];
    assert(seek_play(service, &state, 30000, 20000, 20000) ==
           seek_frames(&state, 20000u * 16u));
    assert(h2_atomic_load(&state.calls) == 3u);
    assert(!strcmp(state.ranges[0], "bytes=0-"));
    assert(state.ranges[1][0] && !state.ranges[2][0]);
  }

  /* Offset past the end: a claimed length far beyond the file aims inside
   * its last (EOS) page, which cannot anchor a timeline. The fallback skips
   * through the file, finds the start is past its end and ends the item
   * there with the real length and nothing written. */
  state.server = SEEK_SERVER_RANGE;
  assert(seek_play(service, &state, 100000000, 99999999, 99999999) == 0u);
  assert(h2_atomic_load(&state.calls) == 3u);
  assert(!state.ranges[2][0]);

  /* Rejections touch nothing: start at or past a known length, bad index. */
  h2_gizclaw_player_status_t before, after;
  assert(h2_gizclaw_player_get_status(service, &before) == H2_PAL_OK);
  assert(h2_gizclaw_player_play_index_at(service, 0, 100000000) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_play_index_at(service, 1, 0) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_play_index_at(NULL, 0, 0) == H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_get_status(service, &after) == H2_PAL_OK);
  assert(!memcmp(&before, &after, sizeof(before)));

  /* A remotely pushed item carries no length: timed starts play from 0. */
  gizclaw_rpc_v1_ClientDeviceAudioPlayerPlaylistSetRequest* push =
      calloc(1, sizeof(*push));
  assert(push);
  push->items_count = 1;
  strcpy(push->items[0].url, "https://example.test/pushed.ogg");
  h2_gizclaw_rpc_provider_response_t response;
  assert(device_call(
             service, H2_GIZCLAW_TOOL_AUDIOPLAYER_PLAYLIST_SET,
             gizclaw_rpc_v1_ClientDeviceAudioPlayerPlaylistSetRequest_fields,
             push, &response) == 0);
  free(push);
  h2_atomic_store(&state.calls, 0u);
  h2_atomic_store(&state.writes, 0u);
  memset(state.ranges, 0, sizeof(state.ranges));
  assert(h2_gizclaw_player_play_index_at(service, 0, 20000) == H2_PAL_OK);
  assert(h2_gizclaw_player_get_status(service, &after) == H2_PAL_OK);
  assert(after.position_ms == 0);
  speaker_wait_player(service, "ended");
  assert(h2_atomic_load(&state.writes) == seek_frames(&state, 0));
  assert(h2_atomic_load(&state.calls) == 1u && !state.ranges[0][0]);

  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_test_set_telemetry_send(NULL, NULL);
}

static void test_device_seek_reuses_download_storage(void) {
  const unsigned modes[] = {SEEK_SERVER_RANGE, SEEK_SERVER_MISPLACE,
                            SEEK_SERVER_NOT_206, SEEK_SERVER_RETOTAL,
                            SEEK_SERVER_IGNORE};
  h2_gizclaw_test_set_telemetry_send(device_telemetry, NULL);
  for (size_t i = 0u; i < sizeof(modes) / sizeof(modes[0]); ++i) {
    static seek_test_state_t state;
    memset(&state, 0, sizeof(state));
    seek_test_state_atomics_init(&state);
    seek_fixture_build(&state);
    state.server = modes[i];
    seek_ring_memory_t memory = {.mutex = PTHREAD_MUTEX_INITIALIZER};
    const h2_pal_mem_vtable_t mem_vtable = {.alloc = seek_ring_alloc,
                                            .realloc = seek_ring_realloc,
                                            .free = seek_ring_free};
    const h2_pal_mem_api_t allocator = {.user = &memory, .vtable = &mem_vtable};
    const h2_pal_audio_vtable_t audio_vtable = {
        .get_info = seek_audio_info,
        .start_speaker = seek_speaker,
        .create_track = seek_track_create};
    const h2_pal_audio_api_t audio = {.user = &state, .vtable = &audio_vtable};
    const h2_pal_http_vtable_t http_vtable = {.request = seek_http};
    const h2_pal_http_api_t http = {.user = &state, .vtable = &http_vtable};
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    service->client_config.audio = &audio;
    service->client_config.http = &http;
    service->client_config.allocator = &allocator;
    service->client_config.audio_buffer_bytes = 262144u;
    assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    assert(seek_play(service, &state, 30000u, 20000u, 20000u) ==
           seek_frames(&state, 20000u * 16u));
    assert(h2_atomic_load(&state.calls) == (modes[i] == SEEK_SERVER_RANGE ? 2u
                                            : modes[i] == SEEK_SERVER_IGNORE
                                                ? 1u
                                                : 3u));
    pthread_mutex_lock(&memory.mutex);
    assert(memory.ring_attempts == 1u && memory.ring == NULL);
    pthread_mutex_unlock(&memory.mutex);
    /* EOS releases the download ring, but background status telemetry can
     * still allocate on this same allocator. Join every owner before judging
     * total resources; never use an in-flight telemetry count as a baseline. */
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    pthread_mutex_lock(&memory.mutex);
    assert(memory.live == 0u && memory.ring == NULL);
    pthread_mutex_unlock(&memory.mutex);
    pthread_mutex_destroy(&memory.mutex);
    h2_atomic_uint_destroy(&state.calls);
    h2_atomic_uint_destroy(&state.writes);
  }
  h2_gizclaw_test_set_telemetry_send(NULL, NULL);
}

/* Delegate real tasks and playback, faulting only the named HTTP producer.
 * Keep its first request alive after cancellation until a successful join,
 * so a failed join cannot silently reset or free its borrowed request state. */
typedef struct seek_download_faults {
  pthread_mutex_t mutex;
  seek_test_state_t* player;
  seek_ring_memory_t* memory;
  h2_pal_task_t* download;
  int (*cancel)(void* user);
  void* cancel_user;
  unsigned attempts, starts, joins, joined, requests;
  unsigned fail_start_at;
  bool fail_first_join, hold_join, release_http, block_pcm;
  h2_atomic_uint_t join_failures, blocked_writes, closes;
  h2_pal_audio_track_t track;
} seek_download_faults_t;

static int seek_download_start(void* user, const h2_pal_task_options_t* options,
                               h2_pal_task_entry_t entry, void* context,
                               h2_pal_task_t** out) {
  seek_download_faults_t* faults = user;
  const bool download =
      options && options->name &&
      !strcmp(options->name, H2_GIZCLAW_AUDIO_DOWNLOAD_TASK_NAME_VALUE);
  if (download) {
    pthread_mutex_lock(&faults->mutex);
    assert(faults->download == NULL);
    const bool fail = ++faults->attempts == faults->fail_start_at;
    pthread_mutex_unlock(&faults->mutex);
    if (fail) {
      *out = NULL;
      return H2_PAL_ERR_TASK;
    }
  }
  int rc = h2_pal_task_start(h2_desktop_platform_task_api(), options, entry,
                             context, out);
  if (download && rc == H2_PAL_OK) {
    pthread_mutex_lock(&faults->mutex);
    faults->download = *out;
    ++faults->starts;
    pthread_mutex_unlock(&faults->mutex);
  }
  return rc;
}

static int seek_download_join(void* user, h2_pal_task_t* task) {
  seek_download_faults_t* faults = user;
  pthread_mutex_lock(&faults->mutex);
  const bool download = task == faults->download;
  if (download) {
    ++faults->joins;
    assert(faults->cancel && faults->cancel(faults->cancel_user));
    pthread_mutex_lock(&faults->memory->mutex);
    assert(faults->memory->ring != NULL && faults->memory->ring_attempts == 1u);
    pthread_mutex_unlock(&faults->memory->mutex);
    if (faults->hold_join || (faults->fail_first_join && faults->joins == 1u)) {
      h2_atomic_fetch_add(&faults->join_failures, 1u);
      pthread_mutex_unlock(&faults->mutex);
      return H2_PAL_ERR_TASK;
    }
    faults->release_http = true;
  }
  pthread_mutex_unlock(&faults->mutex);
  int rc = h2_pal_task_join(h2_desktop_platform_task_api(), task);
  if (download && rc == H2_PAL_OK) {
    pthread_mutex_lock(&faults->mutex);
    assert(faults->download == task);
    faults->download = NULL;
    ++faults->joined;
    pthread_mutex_unlock(&faults->mutex);
  }
  return rc;
}

static int seek_download_http(void* user, const h2_pal_http_request_t* request,
                              h2_pal_http_response_t* response) {
  seek_download_faults_t* faults = user;
  pthread_mutex_lock(&faults->mutex);
  const bool first = ++faults->requests == 1u;
  faults->cancel = request->cancel_cb;
  faults->cancel_user = request->cancel_user;
  pthread_mutex_unlock(&faults->mutex);
  const int rc = seek_http(faults->player, request, response);
  if (!first) return rc;
  for (;;) {
    pthread_mutex_lock(&faults->mutex);
    const bool released = faults->release_http;
    pthread_mutex_unlock(&faults->mutex);
    if (released && request->cancel_cb(request->cancel_user))
      return H2_PAL_ERR_CLOSED;
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
  }
}

static int seek_download_write(h2_pal_audio_track_t* track,
                               const h2_audio_frame_t* frame,
                               uint32_t timeout_ms) {
  seek_download_faults_t* faults = track->user;
  if (faults->block_pcm) {
    h2_atomic_fetch_add(&faults->blocked_writes, 1u);
    return H2_PAL_ERR_WOULD_BLOCK;
  }
  h2_pal_audio_track_t inner = {.user = faults->player};
  return seek_pcm_write(&inner, frame, timeout_ms);
}
static int seek_download_close(h2_pal_audio_track_t* track) {
  seek_download_faults_t* faults = track->user;
  h2_atomic_fetch_add(&faults->closes, 1u);
  return H2_PAL_OK;
}
static int seek_download_track(void* user,
                               const h2_audio_track_config_t* config,
                               h2_pal_audio_track_t** out) {
  (void)config;
  seek_download_faults_t* faults = user;
  faults->track = (h2_pal_audio_track_t){.user = faults,
                                         .write = seek_download_write,
                                         .drain = seek_pcm_drain,
                                         .close = seek_download_close};
  *out = &faults->track;
  return H2_PAL_OK;
}

static void seek_download_wait(h2_atomic_uint_t* counter) {
  for (unsigned n = 0u; n < 5000u; ++n) {
    if (h2_atomic_load(counter) != 0u) return;
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
  }
  assert(!"download fault boundary was not reached");
}

static void test_device_seek_download_failures_and_stop(void) {
  for (unsigned scenario = 0u; scenario < 3u; ++scenario) {
    static seek_test_state_t state;
    memset(&state, 0, sizeof(state));
    seek_test_state_atomics_init(&state);
    seek_fixture_build(&state);
    state.server = SEEK_SERVER_RANGE;
    seek_ring_memory_t memory = {.mutex = PTHREAD_MUTEX_INITIALIZER};
    seek_download_faults_t faults = {.mutex = PTHREAD_MUTEX_INITIALIZER,
                                     .player = &state,
                                     .memory = &memory,
                                     .fail_first_join = scenario == 0u,
                                     .fail_start_at = scenario == 1u ? 2u : 0u,
                                     .hold_join = scenario == 2u,
                                     .block_pcm = scenario == 2u};
    assert(h2_atomic_uint_init(&faults.join_failures, 0u) == H2_ATOMIC_OK);
    assert(h2_atomic_uint_init(&faults.blocked_writes, 0u) == H2_ATOMIC_OK);
    assert(h2_atomic_uint_init(&faults.closes, 0u) == H2_ATOMIC_OK);
    const h2_pal_mem_vtable_t mv = {.alloc = seek_ring_alloc,
                                    .realloc = seek_ring_realloc,
                                    .free = seek_ring_free};
    const h2_pal_mem_api_t allocator = {.user = &memory, .vtable = &mv};
    const h2_pal_task_vtable_t tv = {.start = seek_download_start,
                                     .join = seek_download_join};
    const h2_pal_task_api_t tasks = {.user = &faults, .vtable = &tv};
    const h2_pal_http_vtable_t hv = {.request = seek_download_http};
    const h2_pal_http_api_t http = {.user = &faults, .vtable = &hv};
    const h2_pal_audio_vtable_t av = {.get_info = seek_audio_info,
                                      .start_speaker = seek_speaker,
                                      .create_track = seek_download_track};
    const h2_pal_audio_api_t audio = {.user = &faults, .vtable = &av};
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    service->config.task = &tasks;
    service->client_config.audio = &audio;
    service->client_config.http = &http;
    service->client_config.allocator = &allocator;
    service->client_config.audio_buffer_bytes = 262144u;
    assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
    h2_gizclaw_test_set_telemetry_send(device_telemetry, NULL);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    pthread_mutex_lock(&memory.mutex);
    const unsigned baseline = memory.live;
    pthread_mutex_unlock(&memory.mutex);
    if (scenario < 2u) {
      /* A failed probe join or failed ranged task start falls back to plain
       * playback, with the same ring and exactly the requested PCM origin. */
      assert(seek_play(service, &state, 30000u, 20000u, 20000u) ==
             seek_frames(&state, 20000u * 16u));
      assert(h2_atomic_load(&state.calls) == 2u && state.ranges[1][0] == '\0');
      assert(faults.attempts == (scenario == 0u ? 2u : 3u));
      assert(faults.starts == 2u && faults.joined == 2u);
      assert(h2_atomic_load(&faults.join_failures) ==
             (scenario == 0u ? 1u : 0u));
    } else {
      h2_gizclaw_player_playlist_entry_t entry = {
          .url = device_span("https://example.test/episode.ogg"),
          .duration_ms = 30000u};
      assert(h2_gizclaw_player_playlist_set(service, &entry, 1u) == H2_PAL_OK);
      assert(h2_gizclaw_player_play_index_at(service, 0u, 0u) == H2_PAL_OK);
      seek_download_wait(&faults.blocked_writes);
      assert(h2_gizclaw_player_stop(service) == H2_PAL_OK);
      seek_download_wait(&faults.join_failures);
      assert(h2_gizclaw_service_stop(service) == H2_PAL_ERR_TASK);
      assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
      pthread_mutex_lock(&memory.mutex);
      assert(memory.ring != NULL && memory.ring_attempts == 1u);
      pthread_mutex_unlock(&memory.mutex);
      pthread_mutex_lock(&faults.mutex);
      assert(faults.download != NULL && faults.starts == 1u &&
             faults.joined == 0u);
      assert(faults.cancel(faults.cancel_user));
      faults.hold_join = false;
      pthread_mutex_unlock(&faults.mutex);
    }
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    pthread_mutex_lock(&memory.mutex);
    assert(memory.ring == NULL && memory.ring_attempts == 1u &&
           memory.live == baseline);
    pthread_mutex_unlock(&memory.mutex);
    assert(h2_atomic_load(&faults.closes) == 1u);
    assert(faults.download == NULL && faults.starts == faults.joined);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    assert(memory.live == 0u);
    pthread_mutex_destroy(&faults.mutex);
    pthread_mutex_destroy(&memory.mutex);
    h2_atomic_uint_destroy(&faults.join_failures);
    h2_atomic_uint_destroy(&faults.blocked_writes);
    h2_atomic_uint_destroy(&faults.closes);
    h2_atomic_uint_destroy(&state.calls);
    h2_atomic_uint_destroy(&state.writes);
    h2_gizclaw_test_set_telemetry_send(NULL, NULL);
  }
}

/* Different URLs carry opposite PCM, so a joined ring must discard every
 * old byte, not merely avoid a second allocation. The PAL boundaries below
 * run the real device worker, HTTP producer, decoder and player commands. */
typedef struct player_handoff_test player_handoff_test_t;
typedef struct player_handoff_track {
  h2_pal_audio_track_t api;
  player_handoff_test_t* test;
  unsigned number;
  bool closed;
} player_handoff_track_t;
struct player_handoff_test {
  pthread_mutex_t mutex;
  h2_gizclaw_service_t* service;
  seek_ring_memory_t* memory;
  player_handoff_track_t tracks[4];
  h2_pal_task_t* download;
  h2_pal_http_cancel_fn cancel;
  void* cancel_user;
  unsigned scenario, requests, created, closes, joined, join_failures, hooks;
  unsigned writes[4], items[4], unsupported_requests, responses_freed;
  unsigned unsupported_stage;
  bool allow_all, hold_join, release_http, connect_unsupported;
};
static int player_handoff_write(h2_pal_audio_track_t* api,
                                const h2_audio_frame_t* frame,
                                uint32_t timeout_ms) {
  (void)timeout_ms;
  player_handoff_track_t* track = api->user;
  player_handoff_test_t* test = track->test;
  assert(frame->bytes == 320u);
  pthread_mutex_lock(&test->mutex);
  assert(!track->closed);
  if (!test->allow_all && test->writes[track->number] != 0u) {
    pthread_mutex_unlock(&test->mutex);
    return H2_PAL_ERR_WOULD_BLOCK;
  }
  const uint8_t* bytes = frame->data;
  const int16_t expected = test->items[track->number] ? -8192 : 8192;
  for (size_t offset = 0u; offset < frame->bytes; offset += 2u)
    assert((int16_t)((uint16_t)bytes[offset] | (uint16_t)bytes[offset + 1u]
                                                   << 8u) == expected);
  ++test->writes[track->number];
  pthread_mutex_unlock(&test->mutex);
  return H2_PAL_OK;
}
static int player_handoff_close(h2_pal_audio_track_t* api) {
  player_handoff_track_t* track = api->user;
  pthread_mutex_lock(&track->test->mutex);
  assert(!track->closed);
  track->closed = true;
  ++track->test->closes;
  pthread_mutex_unlock(&track->test->mutex);
  return H2_PAL_OK;
}
static int player_handoff_create_track(void* user,
                                       const h2_audio_track_config_t* config,
                                       h2_pal_audio_track_t** out) {
  (void)config;
  player_handoff_test_t* test = user;
  pthread_mutex_lock(&test->mutex);
  const unsigned number = test->created++;
  assert(number < 4u);
  player_handoff_track_t* track = &test->tracks[number];
  *track = (player_handoff_track_t){.test = test,
                                    .number = number,
                                    .api = {.user = track,
                                            .write = player_handoff_write,
                                            .drain = seek_pcm_drain,
                                            .close = player_handoff_close}};
  *out = &track->api;
  pthread_mutex_unlock(&test->mutex);
  return H2_PAL_OK;
}
static int player_handoff_http(void* user, const h2_pal_http_request_t* request,
                               h2_pal_http_response_t* response) {
  player_handoff_test_t* test = user;
  assert(request->timeout_ms == INT_MAX);
  if (test->connect_unsupported && request->connect_timeout_ms > 0) {
    assert(request->connect_timeout_ms == 2345);
    pthread_mutex_lock(&test->mutex);
    ++test->unsupported_requests;
    pthread_mutex_unlock(&test->mutex);
    h2_pal_http_response_reset(response);
    response->rejection = H2_PAL_HTTP_REJECTION_CONNECT_TIMEOUT;
    return H2_PAL_ERR_UNSUPPORTED;
  }
  assert(request->connect_timeout_ms == (test->connect_unsupported ? 0 : 2345));
  static uint8_t bodies[2][16044];
  const char* urls[] = {"https://example.test/first.wav",
                        "https://example.test/second.wav"};
  unsigned item = 0u;
  while (item < 2u && (request->url.len != strlen(urls[item]) ||
                       memcmp(request->url.data, urls[item], request->url.len)))
    ++item;
  assert(item < 2u);
  pthread_mutex_lock(&test->mutex);
  const unsigned number = test->requests++;
  assert(number < 4u);
  test->items[number] = item;
  test->cancel = request->cancel_cb;
  test->cancel_user = request->cancel_user;
  pthread_mutex_unlock(&test->mutex);
  if (item == 1u && test->unsupported_stage != 0u) {
    if (test->unsupported_stage == 2u) {
      /* A one-use GET has been consumed; an unsupported redirect scheme
       * resets status_code just like a TLS capability error. Neither error
       * identifies a rejected connection budget or permits replay. */
      response->status_code = 302;
      assert(h2_pal_http_deliver_response_header(request, "Location", 8u,
                                                 "ftp://other.test/file",
                                                 21u) == H2_PAL_OK);
    }
    h2_pal_http_response_reset(response);
    return H2_PAL_ERR_UNSUPPORTED;
  }
  uint8_t* body = bodies[item];
  memcpy(body, "RIFF", 4u);
  put32(body + 4u, 16036u);
  memcpy(body + 8u, "WAVEfmt ", 8u);
  put32(body + 16u, 16u);
  const uint8_t format[] = {1,    0,    1, 0, 0x80, 0x3e, 0, 0,
                            0x80, 0x3e, 0, 0, 1,    0,    8, 0};
  memcpy(body + 20u, format, sizeof(format));
  memcpy(body + 36u, "data", 4u);
  put32(body + 40u, 16000u);
  memset(body + 44u, item ? 96 : 160, 16000u);
  response->status_code = 200;
  static const uint8_t bad[] = "not an audio file";
  const bool invalid = test->scenario == 2u && item == 1u;
  response->content_length = invalid ? sizeof(bad) : sizeof(bodies[item]);
  const int rc = seek_body(request, invalid ? bad : body,
                           invalid ? sizeof(bad) : sizeof(bodies[item]));
  if (test->scenario != 3u || number != 0u) return rc;
  /* Keep the first producer alive through a deliberately failed join.
   * Its borrowed URL and cancel state must not be reset for the next item. */
  for (;;) {
    pthread_mutex_lock(&test->mutex);
    const bool released = test->release_http;
    pthread_mutex_unlock(&test->mutex);
    if (released) {
      assert(request->cancel_cb(request->cancel_user));
      assert(request->url.len == strlen(urls[0]) &&
             !memcmp(request->url.data, urls[0], request->url.len));
      return H2_PAL_ERR_CLOSED;
    }
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
  }
}
static void player_handoff_response_free(void* user,
                                         h2_pal_http_response_t* response) {
  player_handoff_test_t* test = user;
  pthread_mutex_lock(&test->mutex);
  ++test->responses_freed;
  pthread_mutex_unlock(&test->mutex);
  h2_pal_http_response_reset(response);
}
static int player_handoff_start(void* user,
                                const h2_pal_task_options_t* options,
                                h2_pal_task_entry_t entry, void* context,
                                h2_pal_task_t** out) {
  player_handoff_test_t* test = user;
  const bool download =
      options && options->name &&
      !strcmp(options->name, H2_GIZCLAW_AUDIO_DOWNLOAD_TASK_NAME_VALUE);
  if (download) {
    pthread_mutex_lock(&test->mutex);
    assert(test->download == NULL);
    pthread_mutex_unlock(&test->mutex);
  }
  const int rc = h2_pal_task_start(h2_desktop_platform_task_api(), options,
                                   entry, context, out);
  if (download && rc == H2_PAL_OK) {
    pthread_mutex_lock(&test->mutex);
    test->download = *out;
    pthread_mutex_unlock(&test->mutex);
  }
  return rc;
}
static int player_handoff_join(void* user, h2_pal_task_t* task) {
  player_handoff_test_t* test = user;
  pthread_mutex_lock(&test->mutex);
  const bool download = task == test->download;
  if (download) {
    assert(test->cancel && test->cancel(test->cancel_user));
    pthread_mutex_lock(&test->memory->mutex);
    assert(test->memory->ring != NULL && test->memory->ring_attempts == 1u);
    pthread_mutex_unlock(&test->memory->mutex);
    if (test->hold_join) {
      ++test->join_failures;
      pthread_mutex_unlock(&test->mutex);
      return H2_PAL_ERR_TASK;
    }
    test->release_http = true;
  }
  pthread_mutex_unlock(&test->mutex);
  const int rc = h2_pal_task_join(h2_desktop_platform_task_api(), task);
  if (download && rc == H2_PAL_OK) {
    pthread_mutex_lock(&test->mutex);
    test->download = NULL;
    ++test->joined;
    pthread_mutex_unlock(&test->mutex);
  }
  return rc;
}
static int player_handoff_reset(void* user, bool keep_network) {
  (void)keep_network;
  player_handoff_test_t* test = user;
  pthread_mutex_lock(&test->memory->mutex);
  assert(test->memory->ring == NULL);
  pthread_mutex_unlock(&test->memory->mutex);
  pthread_mutex_lock(&test->mutex);
  ++test->hooks;
  pthread_mutex_unlock(&test->mutex);
  return H2_PAL_OK;
}
static void player_handoff_wait(player_handoff_test_t* test,
                                const unsigned* counter) {
  for (unsigned n = 0u; n < 5000u; ++n) {
    pthread_mutex_lock(&test->mutex);
    const bool reached = *counter != 0u;
    pthread_mutex_unlock(&test->mutex);
    if (reached) return;
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
  }
  pthread_mutex_lock(&test->mutex);
  const unsigned scenario = test->scenario, requests = test->requests;
  const unsigned created = test->created, joined = test->joined;
  pthread_mutex_unlock(&test->mutex);
  pthread_mutex_lock(&test->memory->mutex);
  const unsigned attempts = test->memory->ring_attempts;
  pthread_mutex_unlock(&test->memory->mutex);
  h2_gizclaw_player_status_t status = {0};
  const int rc = h2_gizclaw_player_get_status(test->service, &status);
  fprintf(stderr,
          "PLAYER_HANDOFF_BOUNDARY scenario=%u requests=%u "
          "created=%u joined=%u ring_attempts=%u status_rc=%d state=%s "
          "error_code=%s\n",
          scenario, requests, created, joined, attempts, rc, status.state,
          status.error_code);
  assert(!"player handoff boundary was not reached");
}
static void player_handoff_wait_ring_released(seek_ring_memory_t* memory) {
  for (unsigned n = 0u; n < 5000u; ++n) {
    pthread_mutex_lock(&memory->mutex);
    const bool released = memory->ring == NULL;
    pthread_mutex_unlock(&memory->mutex);
    if (released) return;
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
  }
  assert(!"idle player retained its download ring");
}
static void test_device_player_reuses_download_handoffs(void) {
  /* Repeat each lifecycle scenario with Fetch's explicit rejection, then
   * reject generic TLS/redirect errors without replaying a consumed GET. */
  for (unsigned mode = 0u; mode < 14u; ++mode) {
    const unsigned scenario = mode < 12u ? mode % 6u : 2u;
    seek_ring_memory_t memory = {.mutex = PTHREAD_MUTEX_INITIALIZER};
    player_handoff_test_t test = {
        .mutex = PTHREAD_MUTEX_INITIALIZER,
        .memory = &memory,
        .scenario = scenario,
        .allow_all = scenario == 1u,
        .hold_join = scenario == 3u,
        .connect_unsupported = mode >= 6u && mode < 12u,
        .unsupported_stage = mode >= 12u ? mode - 11u : 0u};
    const h2_pal_mem_vtable_t mv = {.alloc = seek_ring_alloc,
                                    .realloc = seek_ring_realloc,
                                    .free = seek_ring_free};
    const h2_pal_mem_api_t mem = {.user = &memory, .vtable = &mv};
    const h2_pal_audio_vtable_t av = {
        .get_info = seek_audio_info,
        .start_speaker = seek_speaker,
        .create_track = player_handoff_create_track};
    const h2_pal_audio_api_t audio = {.user = &test, .vtable = &av};
    const h2_pal_http_vtable_t hv = {
        .request = player_handoff_http,
        .response_free = player_handoff_response_free};
    const h2_pal_http_api_t http = {.user = &test, .vtable = &hv};
    const h2_pal_task_vtable_t tv = {.start = player_handoff_start,
                                     .join = player_handoff_join};
    const h2_pal_task_api_t tasks = {.user = &test, .vtable = &tv};
    const h2_gizclaw_vtable_t hooks = {.request_factory_reset =
                                           player_handoff_reset};
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    test.service = service;
    service->config.task = &tasks;
    service->client_config.audio = &audio;
    service->client_config.http = &http;
    service->client_config.allocator = &mem;
    service->client_config.audio_buffer_bytes = 262144u;
    service->client_config.audio_prebuffer_bytes = 640u;
    service->client_config.connect_timeout_ms = 2345;
    service->client_config.user = &test;
    service->client_config.vtable = &hooks;
    assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
    h2_gizclaw_test_set_telemetry_send(device_telemetry, NULL);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    const h2_gizclaw_player_playlist_entry_t entries[] = {
        {.url = device_span("https://example.test/first.wav")},
        {.url = device_span("https://example.test/second.wav")}};
    assert(h2_gizclaw_player_playlist_set(service, entries, 2u) == H2_PAL_OK);
    assert(h2_gizclaw_player_play_index(service, 0u) == H2_PAL_OK);
    player_handoff_wait(&test, &test.writes[0]);
    if (scenario == 0u || scenario == 2u || scenario == 3u) {
      assert(h2_gizclaw_player_play_index(service, 1u) == H2_PAL_OK);
      if (scenario == 3u) {
        player_handoff_wait(&test, &test.join_failures);
        pthread_mutex_lock(&test.mutex);
        assert(test.requests == 1u && test.created == 1u && test.joined == 0u);
        assert(test.cancel(test.cancel_user));
        test.hold_join = false;
        pthread_mutex_unlock(&test.mutex);
      }
      if (scenario == 2u) {
        speaker_wait_player(service, "error");
        h2_gizclaw_player_status_t status;
        assert(h2_gizclaw_player_get_status(service, &status) == H2_PAL_OK);
        char code[16];
        (void)snprintf(code, sizeof(code), "pal:%d", H2_PAL_ERR_UNSUPPORTED);
        assert(status.error_code[0] != '\0' &&
               !strcmp(status.error_code, code));
        pthread_mutex_lock(&memory.mutex);
        assert(memory.ring == NULL);
        pthread_mutex_unlock(&memory.mutex);
      } else {
        player_handoff_wait(&test, &test.writes[1]);
        if (scenario == 0u) {
          assert(h2_gizclaw_player_play_index(service, 0u) == H2_PAL_OK);
          player_handoff_wait(&test, &test.writes[2]);
        }
        assert(h2_gizclaw_player_stop(service) == H2_PAL_OK);
        player_handoff_wait_ring_released(&memory);
      }
    } else if (scenario == 1u) {
      speaker_wait_player(service, "ended");
      pthread_mutex_lock(&memory.mutex);
      assert(memory.ring == NULL);
      pthread_mutex_unlock(&memory.mutex);
    } else if (scenario == 4u) {
      gizclaw_rpc_v1_ClientDeviceFactoryResetRequest request = {0};
      h2_gizclaw_rpc_provider_response_t response;
      assert(device_call(service, H2_GIZCLAW_TOOL_DEVICE_FACTORY_RESET,
                         gizclaw_rpc_v1_ClientDeviceFactoryResetRequest_fields,
                         &request, &response) == H2_PAL_OK);
      assert(response.on_complete != NULL);
      response.on_complete(response.complete_user, H2_PAL_OK);
      player_handoff_wait(&test, &test.hooks);
    }
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    const unsigned expected = scenario == 0u ? 3u : scenario < 4u ? 2u : 1u;
    assert(test.requests == expected && test.created == expected &&
           test.closes == expected && test.joined == expected);
    assert(test.unsupported_requests ==
           (test.connect_unsupported ? expected : 0u));
    assert(test.responses_freed == test.requests + test.unsupported_requests);
    assert(memory.ring == NULL && memory.ring_attempts == 1u);
    if (scenario == 1u)
      assert(test.writes[0] == 100u && test.writes[1] == 100u);
    if (scenario == 2u) assert(test.writes[0] == 1u && test.writes[1] == 0u);
    if (scenario == 3u) assert(test.join_failures > 0u);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    assert(memory.live == 0u);
    pthread_mutex_destroy(&test.mutex);
    pthread_mutex_destroy(&memory.mutex);
    h2_gizclaw_test_set_telemetry_send(NULL, NULL);
  }
}

/* 30 s of 8 kHz unsigned 8-bit mono WAV: 480000 samples at 16 kHz. */
static size_t format_wav_build(uint8_t* out) {
  const uint32_t samples = 8000u * 30u;
  memcpy(out, "RIFF", 4);
  put32(out + 4, 36u + samples);
  memcpy(out + 8, "WAVEfmt ", 8);
  put32(out + 16, 16);
  const uint8_t format[16] = {1,    0,    1, 0, 0x40, 0x1F, 0, 0,
                              0x40, 0x1F, 0, 0, 1,    0,    8, 0};
  memcpy(out + 20, format, sizeof(format));
  memcpy(out + 36, "data", 4);
  put32(out + 40, samples);
  for (uint32_t i = 0; i < samples; ++i)
    out[44u + i] = (uint8_t)(128 + (int)(i % 16u) * 4 - 32);
  return 44u + samples;
}
/* 417 silent MPEG-2.5 Layer III mono frames at 8 kHz, 576 samples each:
 * 480384 samples at 16 kHz. With `info` an Info (CBR) frame declaring them
 * comes first and every frame is 8 kbit/s (72 bytes); without it there is
 * no tag and every other frame is 16 kbit/s (144 bytes). */
static size_t format_mp3_frames(uint8_t* out, bool info) {
  size_t n = 0;
  if (info) {
    memset(out, 0, 72);
    const uint8_t header[4] = {0xFF, 0xE3, 0x18, 0xC4};
    memcpy(out, header, sizeof(header));
    memcpy(out + 13, "Info", 4);
    put32(out + 17, 0);
    out[20] = 1; /* Frame count follows. */
    const uint8_t count[4] = {0, 0, 417u >> 8, 417u & 0xFF};
    memcpy(out + 21, count, sizeof(count));
    n = 72;
  }
  for (size_t i = 0; i < 417u; ++i) {
    const bool wide = !info && (i & 1u);
    const size_t len = wide ? 144u : 72u;
    memset(out + n, 0, len);
    const uint8_t header[4] = {0xFF, 0xE3, wide ? 0x28 : 0x18, 0xC4};
    memcpy(out + n, header, sizeof(header));
    n += len;
  }
  return n;
}
static size_t format_mp3_cbr_build(uint8_t* out) {
  return format_mp3_frames(out, true);
}
static size_t format_mp3_vbr_build(uint8_t* out) {
  return format_mp3_frames(out, false);
}

/* MP3 and WAV go through the same player, timed start and fallbacks as
 * Ogg/Opus. WAV and an Info-tagged CBR MP3 range to the exact frame; a VBR
 * MP3 cannot be placed by byte offset, so the probe itself is skipped
 * through, still exactly, without a second request. */
static void test_device_player_formats(void) {
  static seek_test_state_t state;
  static uint8_t body[8000u * 30u + 64u];
  memset(&state, 0, sizeof(state));
  seek_test_state_atomics_init(&state);
  const h2_pal_audio_vtable_t audio_vtable = {
      .get_info = seek_audio_info,
      .start_speaker = seek_speaker,
      .create_track = seek_track_create};
  const h2_pal_audio_api_t audio = {.user = &state, .vtable = &audio_vtable};
  const h2_pal_http_vtable_t http_vtable = {.request = seek_http};
  const h2_pal_http_api_t http = {.user = &state, .vtable = &http_vtable};
  test_env_t env;
  h2_gizclaw_service_t* service = seek_service(&env, &audio, &http);
  const struct {
    size_t (*build)(uint8_t* out);
    uint64_t plain16;
    const char* seek_range; /* NULL: the probe is skipped through. */
  } formats[] = {
      {format_wav_build, 480000u, "bytes=159980-"},
      {format_mp3_cbr_build, 480384u, "bytes=19512-"},
      {format_mp3_vbr_build, 480384u, NULL},
  };
  for (size_t k = 0; k < 3u; ++k) {
    const unsigned requests = formats[k].seek_range ? 2u : 1u;
    state.body = body;
    state.body_len = formats[k].build(body);
    state.plain16 = formats[k].plain16;
    state.server = SEEK_SERVER_RANGE;
    assert(seek_play(service, &state, 30000, 0, 0) == seek_frames(&state, 0));
    assert(h2_atomic_load(&state.calls) == 1u && !state.ranges[0][0]);
    assert(seek_play(service, &state, 30000, 20000, 20000) ==
           seek_frames(&state, 20000u * 16u));
    assert(h2_atomic_load(&state.calls) == requests);
    assert(!strcmp(state.ranges[0], "bytes=0-"));
    assert(formats[k].seek_range
               ? !strcmp(state.ranges[1], formats[k].seek_range)
               : !state.ranges[1][0]);
    state.server = SEEK_SERVER_IGNORE;
    assert(seek_play(service, &state, 30000, 20000, 20000) ==
           seek_frames(&state, 20000u * 16u));
    assert(h2_atomic_load(&state.calls) == 1u);
    const unsigned bad[] = {SEEK_SERVER_MISPLACE, SEEK_SERVER_NOT_206,
                            SEEK_SERVER_RETOTAL};
    for (size_t i = 0; i < 3u; ++i) {
      state.server = bad[i];
      assert(seek_play(service, &state, 30000, 20000, 20000) ==
             seek_frames(&state, 20000u * 16u));
      /* Probe, refused seek, plain GET; or the probe alone. */
      assert(h2_atomic_load(&state.calls) == (formats[k].seek_range ? 3u : 1u));
    }
  }

  /* Anything else is refused before it plays, with the PAL code. */
  static const char html[] = "<!DOCTYPE html><title>404</title>";
  state.body = (const uint8_t*)html;
  state.body_len = sizeof(html) - 1u;
  state.server = SEEK_SERVER_RANGE;
  h2_atomic_store(&state.writes, 0u);
  h2_gizclaw_player_playlist_entry_t entry = {
      .url = device_span("https://example.test/missing.mp3")};
  assert(h2_gizclaw_player_playlist_set(service, &entry, 1) == H2_PAL_OK);
  assert(h2_gizclaw_player_play_index(service, 0) == H2_PAL_OK);
  speaker_wait_player(service, "error");
  h2_gizclaw_player_status_t status;
  assert(h2_gizclaw_player_get_status(service, &status) == H2_PAL_OK);
  char code[16];
  (void)snprintf(code, sizeof(code), "pal:%d", H2_PAL_ERR_UNSUPPORTED);
  assert(!strcmp(status.error_code, code));
  assert(h2_atomic_load(&state.writes) == 0u);

  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_test_set_telemetry_send(NULL, NULL);
}

static h2_pal_result_t seek_resolve_sound(void* user, const char* name,
                                          char* out_url, size_t capacity) {
  (void)user;
  assert(strcmp(name, "episode") == 0);
  (void)snprintf(out_url, capacity, "https://example.test/episode.ogg");
  return H2_PAL_OK;
}
/* Frames a playback of source16 samples writes at rate, within the slack of
 * the stretcher's first and last steps. */
static bool rate_frames_near(unsigned frames, uint64_t source16,
                             uint32_t rate) {
  const uint64_t expected = source16 * 1000u / rate / 160u;
  const uint64_t slack = 2u * 640u / 160u + 1u;
  return frames + slack >= expected && frames <= expected + slack;
}

static void test_device_player_rate(void) {
  static seek_test_state_t state;
  memset(&state, 0, sizeof(state));
  seek_test_state_atomics_init(&state);
  seek_fixture_build(&state);
  const h2_pal_audio_vtable_t audio_vtable = {
      .get_info = seek_audio_info,
      .start_speaker = seek_speaker,
      .create_track = seek_track_create};
  const h2_pal_audio_api_t audio = {.user = &state, .vtable = &audio_vtable};
  const h2_pal_http_vtable_t http_vtable = {.request = seek_http};
  const h2_pal_http_api_t http = {.user = &state, .vtable = &http_vtable};
  const h2_gizclaw_vtable_t vtable = {.resolve_sound_url = seek_resolve_sound};
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  service->client_config.audio = &audio;
  service->client_config.http = &http;
  service->client_config.vtable = &vtable;
  service->client_config.audio_buffer_bytes = 4096;
  assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
  h2_gizclaw_test_set_telemetry_send(device_telemetry, NULL);
  /* Before the worker runs, like every other player command. */
  assert(h2_gizclaw_player_rate_set(service, 800u) == H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  state.service = service;

  /* The recorded speed until changed; out-of-range and NULL are rejected
   * without touching it. */
  h2_gizclaw_player_status_t status;
  assert(h2_gizclaw_player_get_status(service, &status) == H2_PAL_OK);
  assert(status.rate_permille == H2_GIZCLAW_PLAYER_RATE_NORMAL);
  assert(h2_gizclaw_player_rate_set(service, 499u) == H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_rate_set(service, 2001u) == H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_rate_set(NULL, 800u) == H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_player_get_status(service, &status) == H2_PAL_OK);
  assert(status.rate_permille == H2_GIZCLAW_PLAYER_RATE_NORMAL);

  /* NORMAL is the passthrough: exactly the frames of today's player. */
  assert(seek_play(service, &state, 30000, 0, 0) == seek_frames(&state, 0));

  /* Slower and faster: about 1/rate as many frames, and the item still ends
   * with its real length on the media timeline. */
  const uint32_t rates[] = {800u, 500u, 2000u};
  for (size_t i = 0; i < 3u; ++i) {
    assert(h2_gizclaw_player_rate_set(service, rates[i]) == H2_PAL_OK);
    assert(h2_gizclaw_player_get_status(service, &status) == H2_PAL_OK);
    assert(status.rate_permille == rates[i]);
    const unsigned frames = seek_play(service, &state, 30000, 0, 0);
    assert(rate_frames_near(frames, state.plain16, rates[i]));
    assert(!state.position_regressed);
  }

  /* A timed start at a slow rate lands on the same granule-exact start and
   * stretches only what follows it. */
  assert(h2_gizclaw_player_rate_set(service, 800u) == H2_PAL_OK);
  const unsigned timed = seek_play(service, &state, 30000, 20000, 20000);
  assert(h2_atomic_load(&state.calls) == 2u);
  assert(rate_frames_near(timed, state.plain16 - 20000u * 16u, 800u));
  assert(!state.position_regressed);

  /* Changing the rate mid-item continues the same download: slow for the
   * first 5 s of output, then the recorded speed for the rest. */
  state.switch_at = 500u;
  state.switch_rate = H2_GIZCLAW_PLAYER_RATE_NORMAL;
  const unsigned switched = seek_play(service, &state, 30000, 0, 0);
  assert(h2_atomic_load(&state.calls) == 1u);
  assert(!state.position_regressed);
  /* 500 frames at 0.8x stand for about 4 s of source. */
  const uint64_t slow16 = 500u * 160u * 800u / 1000u;
  assert(rate_frames_near(switched - 500u, state.plain16 - slow16, 1000u));
  /* And back to a slow rate mid-item from NORMAL. */
  state.switch_rate = 800u;
  const unsigned slowed = seek_play(service, &state, 30000, 0, 0);
  assert(h2_atomic_load(&state.calls) == 1u);
  assert(!state.position_regressed);
  assert(rate_frames_near(slowed - 500u, state.plain16 - 500u * 160u, 800u));
  /* The widest switch: the queue still holds 2x output (two source frames
   * per frame) when 0.5x output (half a source frame per frame) follows.
   * Each queued frame is subtracted at the rate that produced it, so the
   * position neither jumps ahead nor steps back. */
  assert(h2_gizclaw_player_rate_set(service, 2000u) == H2_PAL_OK);
  state.switch_rate = 500u;
  const unsigned widest = seek_play(service, &state, 30000, 0, 0);
  assert(!state.position_regressed);
  /* The switch lands inside a 32 ms step whose remaining frames are still
   * 2x output, so up to one step (about 3 frames, 12 frames at 0.5x) of
   * source moves to the fast side. */
  const unsigned widest_expected =
      500u + (unsigned)((state.plain16 - 500u * 160u * 2u) * 2u / 160u);
  assert(widest + 20u >= widest_expected && widest <= widest_expected + 6u);
  state.switch_at = 0;

  /* A named sound is a cue, not content: always the recorded speed. */
  assert(h2_gizclaw_player_rate_set(service, 800u) == H2_PAL_OK);
  assert(h2_gizclaw_player_get_status(service, &status) == H2_PAL_OK);
  assert(status.rate_permille == 800u);
  gizclaw_rpc_v1_ClientDeviceSoundPlayRequest sound = {0};
  strcpy(sound.sound, "episode");
  h2_gizclaw_rpc_provider_response_t response;
  h2_atomic_store(&state.calls, 0u);
  h2_atomic_store(&state.writes, 0u);
  assert(device_call(service, H2_GIZCLAW_TOOL_SOUND_PLAY,
                     gizclaw_rpc_v1_ClientDeviceSoundPlayRequest_fields, &sound,
                     &response) == 0);
  assert(response.on_complete != NULL);
  response.on_complete(response.complete_user, H2_PAL_OK);
  for (unsigned i = 0; h2_gizclaw_device_action_pending_internal(service);
       ++i) {
    assert(i < 5000u && "sound action did not finish");
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  assert(h2_atomic_load(&state.writes) == seek_frames(&state, 0));

  state.service = NULL;
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_player_rate_set(service, 800u) == H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_test_set_telemetry_send(NULL, NULL);
}

#ifdef H2_GIZCLAW_PLAYER_LIVE
/* Manual: a timed start against a real HTTPS server through the desktop
 * coreHTTP provider. Every request, its Range, status and Content-Range are
 * logged; the PCM written after the start is compared with a whole-file
 * decode of the same item to prove the reported position is exact.
 *   h2_gizclaw_player_live_test <url> <whole-file.pcm> <duration_ms> <start_ms>
 * The PCM oracle is `h2_gizclaw_ogg_opus_test <file.ogg> <file.pcm>`. */
typedef struct live_call {
  char range[48], content_range[96];
  h2_pal_http_response_header_fn inner;
  void* inner_user;
  int rc, status;
  int64_t content_length;
  uint64_t bytes, started_ms, ended_ms;
  h2_pal_http_read_fn read;
  void* read_user;
} live_call_t;
typedef struct live_state {
  h2_pal_http_api_t real;
  h2_gizclaw_service_t* service;
  live_call_t calls[8];
  h2_atomic_uint_t call_count;
  uint8_t* pcm;
  size_t pcm_len, pcm_cap;
  bool have_first;
  uint64_t first_position_ms, first_write_ms, command_ms;
} live_state_t;
static live_state_t s_live;
static uint64_t live_now(void) {
  uint64_t now = 0;
  (void)h2_pal_time_get_monotonic_ms(h2_desktop_platform_time_api(), &now);
  return now;
}
static int live_header(void* user, const h2_pal_http_request_t* request,
                       h2_pal_http_str_t name, h2_pal_http_str_t value) {
  live_call_t* call = user;
  if (name.len == 13 && !strncasecmp(name.data, "content-range", 13) &&
      value.len < sizeof(call->content_range)) {
    memcpy(call->content_range, value.data, value.len);
    call->content_range[value.len] = 0;
  }
  return call->inner ? call->inner(call->inner_user, request, name, value)
                     : H2_PAL_OK;
}
static int live_read(void* user, const h2_pal_http_request_t* request,
                     const uint8_t* chunk, size_t len, size_t total,
                     size_t remaining) {
  live_call_t* call = user;
  call->bytes += len;
  return call->read(call->read_user, request, chunk, len, total, remaining);
}
static int live_http(void* user, const h2_pal_http_request_t* request,
                     h2_pal_http_response_t* response) {
  live_state_t* state = user;
  const unsigned index = h2_atomic_fetch_add(&state->call_count, 1u);
  assert(index < 8u);
  live_call_t* call = &state->calls[index];
  for (size_t i = 0; i < request->header_count; ++i)
    if (request->headers[i].value.len < sizeof(call->range))
      memcpy(call->range, request->headers[i].value.data,
             request->headers[i].value.len);
  h2_pal_http_request_t copy = *request;
  call->inner = request->response_header_cb;
  call->inner_user = request->response_header_user;
  call->read = request->read_cb;
  call->read_user = request->user;
  copy.response_header_cb = live_header;
  copy.response_header_user = call;
  copy.read_cb = live_read;
  copy.user = call;
  call->started_ms = live_now();
  call->rc = state->real.vtable->request(state->real.user, &copy, response);
  call->ended_ms = live_now();
  call->status = response->status_code;
  call->content_length = response->content_length;
  return call->rc;
}
static void live_free(void* user, h2_pal_http_response_t* response) {
  live_state_t* state = user;
  h2_pal_http_response_free(&state->real, response);
}
static int live_audio_info(void* user, h2_audio_info_t* out) {
  (void)user;
  *out = (h2_audio_info_t){
      .available = 1,
      .playback_supported = 1,
      .playback_format = {.sample_rate_hz = 16000,
                          .frame_samples_per_channel = 160,
                          .channels = 1,
                          .sample_format = H2_AUDIO_SAMPLE_S16LE}};
  return H2_PAL_OK;
}
static int live_speaker(void* user) {
  (void)user;
  return H2_PAL_OK;
}
static int live_write(h2_pal_audio_track_t* track,
                      const h2_audio_frame_t* frame, uint32_t timeout_ms) {
  (void)track;
  (void)timeout_ms;
  live_state_t* state = &s_live;
  if (!state->have_first) {
    /* Before the first frame is written the status holds the origin. */
    h2_gizclaw_player_status_t status;
    assert(h2_gizclaw_player_get_status(state->service, &status) == H2_PAL_OK);
    state->first_position_ms = status.position_ms;
    state->first_write_ms = live_now();
    state->have_first = true;
  }
  assert(state->pcm_len + frame->bytes <= state->pcm_cap);
  memcpy(state->pcm + state->pcm_len, frame->data, frame->bytes);
  state->pcm_len += frame->bytes;
  return H2_PAL_OK;
}
static int live_drain(h2_pal_audio_track_t* track, uint32_t timeout_ms) {
  (void)track;
  (void)timeout_ms;
  return H2_PAL_OK;
}
static int live_close(h2_pal_audio_track_t* track) {
  (void)track;
  return H2_PAL_OK;
}
static h2_pal_audio_track_t s_live_track;
static int live_track(void* user, const h2_audio_track_config_t* config,
                      h2_pal_audio_track_t** out) {
  (void)config;
  s_live_track = (h2_pal_audio_track_t){.user = user,
                                        .write = live_write,
                                        .drain = live_drain,
                                        .close = live_close};
  *out = &s_live_track;
  return H2_PAL_OK;
}
static uint8_t* live_load(const char* path, size_t* len) {
  FILE* file = fopen(path, "rb");
  assert(file && fseek(file, 0, SEEK_END) == 0);
  long size = ftell(file);
  assert(size > 0 && fseek(file, 0, SEEK_SET) == 0);
  uint8_t* data = malloc((size_t)size);
  assert(data && fread(data, 1, (size_t)size, file) == (size_t)size);
  fclose(file);
  *len = (size_t)size;
  return data;
}
static int player_live(int argc, char** argv) {
  assert(argc == 6);
  const char* url = argv[2];
  size_t oracle_len = 0;
  uint8_t* oracle = live_load(argv[3], &oracle_len);
  const uint64_t duration_ms = strtoull(argv[4], NULL, 10);
  const uint64_t start_ms = strtoull(argv[5], NULL, 10);
  assert(signal(SIGPIPE, SIG_IGN) != SIG_ERR);
  h2_desktop_network_services_t* network = NULL;
  assert(h2_desktop_network_services_create(0, 0, &network) == H2_PAL_OK);
  const h2_corehttp_config_t http_config = {
      .allocator = h2_desktop_platform_default_allocator(),
      .net = h2_desktop_host_net_api(),
      .time = h2_desktop_platform_time_api(),
      .log = h2_desktop_platform_log_api(),
      .tls_verify = H2_PAL_NET_TLS_VERIFY_DEFAULT,
  };
  h2_corehttp_t* provider = NULL;
  live_state_t* state = &s_live;
  assert(h2_corehttp_create(&http_config, &provider, &state->real) ==
         H2_PAL_OK);
  state->pcm_cap = oracle_len + 320u; /* The last frame is zero-padded. */
  state->pcm = malloc(state->pcm_cap);
  assert(state->pcm);
  const h2_pal_http_vtable_t http_vtable = {.request = live_http,
                                            .response_free = live_free};
  const h2_pal_http_api_t http = {.user = state, .vtable = &http_vtable};
  const h2_pal_audio_vtable_t audio_vtable = {.get_info = live_audio_info,
                                              .start_speaker = live_speaker,
                                              .create_track = live_track};
  const h2_pal_audio_api_t audio = {.user = state, .vtable = &audio_vtable};
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  service->client_config.audio = &audio;
  service->client_config.http = &http;
  service->client_config.log = h2_desktop_platform_log_api();
  service->client_config.connect_timeout_ms = 30000;
  assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
  h2_gizclaw_test_set_telemetry_send(device_telemetry, NULL);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  state->service = service;
  h2_gizclaw_player_playlist_entry_t entry = {.url = device_span(url),
                                              .duration_ms = duration_ms};
  assert(h2_gizclaw_player_playlist_set(service, &entry, 1) == H2_PAL_OK);
  state->command_ms = live_now();
  assert(h2_gizclaw_player_play_index_at(service, 0, start_ms) == H2_PAL_OK);
  h2_gizclaw_player_status_t status;
  assert(h2_gizclaw_player_get_status(service, &status) == H2_PAL_OK);
  printf("command: start_ms=%llu duration_ms=%llu state=%s position_ms=%llu\n",
         (unsigned long long)start_ms, (unsigned long long)duration_ms,
         status.state, (unsigned long long)status.position_ms);
  for (unsigned i = 0;; ++i) {
    assert(h2_gizclaw_player_get_status(service, &status) == H2_PAL_OK);
    if (!strcmp(status.state, "ended") || !strcmp(status.state, "error")) break;
    if (i % 5000u == 0u)
      printf("t=%llus state=%s position_ms=%llu\n",
             (unsigned long long)((live_now() - state->command_ms) / 1000u),
             status.state, (unsigned long long)status.position_ms);
    assert(i < 600000u); /* 10 minutes. */
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  const unsigned calls = h2_atomic_load(&state->call_count);
  for (unsigned i = 0; i < calls; ++i) {
    const live_call_t* call = &state->calls[i];
    printf(
        "request %u: range=%s status=%d content-range=%s content-length=%lld "
        "bytes=%llu rc=%d ms=%llu\n",
        i, call->range[0] ? call->range : "-", call->status,
        call->content_range[0] ? call->content_range : "-",
        (long long)call->content_length, (unsigned long long)call->bytes,
        call->rc, (unsigned long long)(call->ended_ms - call->started_ms));
  }
  printf("end: state=%s position_ms=%llu duration_ms=%llu error=%s\n",
         status.state, (unsigned long long)status.position_ms,
         (unsigned long long)status.duration_ms, status.error_code);
  printf("first frame: position_ms=%llu after %llu ms; pcm bytes=%zu\n",
         (unsigned long long)state->first_position_ms,
         (unsigned long long)(state->first_write_ms - state->command_ms),
         state->pcm_len);
  int failed = strcmp(status.state, "ended") != 0 ||
               status.duration_ms != oracle_len / 32u;
  /* The written PCM must be the whole-file decode from the origin on: find
   * the best alignment near the reported origin and require it to be zero
   * samples away, with the decoder converged after the pre-roll. */
  const int64_t origin = (int64_t)state->first_position_ms * 16;
  const int16_t* got = (const int16_t*)state->pcm;
  const int16_t* want = (const int16_t*)oracle;
  const size_t want_samples = oracle_len / 2u;
  const size_t window = 16000u; /* One second after the first frame. */
  int64_t best_shift = 0;
  double best = -1.0;
  for (int64_t shift = -320; shift <= 320 && state->pcm_len >= 2u * window;
       ++shift) {
    const int64_t base = origin + shift;
    if (base < 0 || (size_t)base + window > want_samples) continue;
    double signal = 0, noise = 0;
    for (size_t i = 0; i < window; ++i) {
      const double a = want[base + (int64_t)i], b = got[i];
      signal += a * a;
      noise += (a - b) * (a - b);
    }
    const double snr = noise > 0 ? 10.0 * log10(signal / noise) : 200.0;
    if (snr > best) {
      best = snr;
      best_shift = shift;
    }
  }
  printf(
      "alignment: best shift=%lld samples, snr=%.1f dB over the first second\n",
      (long long)best_shift, best);
  /* position_ms truncates the origin to whole milliseconds (16 samples). */
  if (state->pcm_len >= 2u * window)
    failed |= best_shift < 0 || best_shift >= 16 || best < 30.0;
  /* Everything after the origin was written exactly once. */
  const size_t exact = (size_t)(origin + best_shift);
  const size_t expected = ((want_samples - exact + 159u) / 160u) * 320u;
  printf("pcm: written=%zu expected=%zu\n", state->pcm_len, expected);
  failed |= state->pcm_len != expected;
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_corehttp_destroy(provider);
  h2_desktop_network_services_destroy(network);
  free(state->pcm);
  free(oracle);
  printf("%s\n", failed ? "LIVE FAIL" : "LIVE PASS");
  return failed;
}
#endif

/* Product tool handlers receive inner payloads unchanged; absent handlers
 * are not installed and cannot be invoked. */
typedef struct product_rpc_state {
  unsigned calls;
  h2_gizclaw_tool_t method;
  uint8_t request[1024];
  size_t request_len;
} product_rpc_state_t;
static int product_rpc(void* user, h2_gizclaw_tool_t method,
                       h2_gizclaw_rpc_bytes_t request,
                       h2_gizclaw_rpc_provider_response_t* out_response) {
  product_rpc_state_t* state = user;
  ++state->calls;
  state->method = method;
  assert(request.len <= sizeof(state->request));
  if (request.len) memcpy(state->request, request.data, request.len);
  state->request_len = request.len;
  /* Both responses are empty messages; success is what the Server counts. */
  *out_response = (h2_gizclaw_rpc_provider_response_t){0};
  return H2_PAL_OK;
}
static void test_device_forwards_find_and_social_ping(void) {
  gizclaw_rpc_v1_ClientDeviceFindRequest find =
      gizclaw_rpc_v1_ClientDeviceFindRequest_init_zero;
  find.has_duration_ms = true;
  find.duration_ms = 8000;
  gizclaw_rpc_v1_ClientSocialPingRequest ping =
      gizclaw_rpc_v1_ClientSocialPingRequest_init_zero;
  memset(ping.from_peer_public_key, 'k', 44);
  ping.has_from_display_name = true;
  strcpy(ping.from_display_name, "Alice");
  ping.has_friend_group_name = true;
  strcpy(ping.friend_group_name, "my-team");
  const struct {
    int method;
    const pb_msgdesc_t* fields;
    const void* message;
  } cases[] = {
      {H2_GIZCLAW_TOOL_DEVICE_FIND,
       gizclaw_rpc_v1_ClientDeviceFindRequest_fields, &find},
      {H2_GIZCLAW_TOOL_SOCIAL_PING,
       gizclaw_rpc_v1_ClientSocialPingRequest_fields, &ping},
  };
  const h2_pal_audio_vtable_t audio_vtable = {.get_info = speaker_audio_info};
  const h2_pal_audio_api_t audio = {.vtable = &audio_vtable};
  for (unsigned with_provider = 0u; with_provider < 2u; ++with_provider) {
    product_rpc_state_t product = {0};
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    /* A device-capable Service: its own provider fronts the product one. */
    service->client_config.audio = &audio;
    service->client_config.model = "fixture";
    const h2_gizclaw_tool_handler_t handlers[] = {
        {H2_GIZCLAW_TOOL_DEVICE_FIND, product_rpc, &product},
        {H2_GIZCLAW_TOOL_SOCIAL_PING, product_rpc, &product}};
    if (with_provider) {
      service->client_config.tool_handlers = handlers;
      service->client_config.tool_handler_count = 2;
    }
    assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
    assert(tool_listed(service, H2_GIZCLAW_TOOL_DEVICE_FIND) ==
           (with_provider != 0));
    for (size_t i = 0; i < 2u; ++i) {
      uint8_t payload[1024];
      pb_ostream_t stream = pb_ostream_from_buffer(payload, sizeof(payload));
      assert(pb_encode(&stream, cases[i].fields, cases[i].message));
      h2_gizclaw_rpc_provider_response_t response;
      memset(&response, 0xa5, sizeof(response));
      assert(
          device_invoke(service, cases[i].method,
                        (h2_gizclaw_rpc_bytes_t){payload, stream.bytes_written},
                        &response) == H2_PAL_OK);
      if (with_provider) {
        assert(product.calls == i + 1u &&
               (int)product.method == cases[i].method);
        assert(product.request_len == stream.bytes_written &&
               memcmp(product.request, payload, stream.bytes_written) == 0);
        assert(!response.has_error && response.payload.len == 0u);
      } else {
        assert(response.has_error &&
               response.error_code == H2_GIZCLAW_RPC_ERROR_UNIMPLEMENTED);
      }
    }
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

/* Deferred factory reset and workspace tools retain response completion. */
typedef struct device_config_state {
  h2_atomic_uint_t factory_resets, workspace_sets;
  bool keep_network, kickoff;
  char workspace_name[257];
} device_config_state_t;

static void device_config_state_atomics_init(device_config_state_t* value) {
  assert(h2_atomic_uint_init(&value->factory_resets, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->workspace_sets, 0) == H2_ATOMIC_OK);
}

static h2_pal_result_t config_factory_reset(void* user, bool keep_network) {
  device_config_state_t* state = user;
  state->keep_network = keep_network;
  h2_atomic_fetch_add(&state->factory_resets, 1);
  return H2_PAL_OK;
}
static h2_pal_result_t config_run_workspace_set(void* user, const char* name,
                                                bool kickoff) {
  device_config_state_t* state = user;
  assert(name != NULL);
  (void)snprintf(state->workspace_name, sizeof(state->workspace_name), "%s",
                 name);
  state->kickoff = kickoff;
  h2_atomic_fetch_add(&state->workspace_sets, 1);
  return H2_PAL_OK;
}

static void test_device_configuration_rpcs(void) {
  const h2_pal_audio_vtable_t audio_vtable = {.get_info = speaker_audio_info};
  const h2_pal_audio_api_t audio = {.vtable = &audio_vtable};
  device_config_state_t state = {0};
  device_config_state_atomics_init(&state);
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  service->client_config.audio = &audio;
  service->client_config.model = "fixture";
  service->client_config.user = &state;
  /* No hooks yet: the library must answer UNIMPLEMENTED rather than forward. */
  const h2_gizclaw_vtable_t bare = {0};
  service->client_config.vtable = &bare;
  assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
  /* Reserving a device action cancels playback, which marks the player status
   * dirty and makes the worker submit audioplayer telemetry. Route it to the
   * test sink instead of the unconnected client, as the other device tests do.
   */
  h2_gizclaw_test_set_telemetry_send(device_telemetry, NULL);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);

  h2_gizclaw_rpc_provider_response_t response;
  gizclaw_rpc_v1_ClientDeviceFactoryResetRequest reset = {0};
  gizclaw_rpc_v1_ClientRunWorkspaceSetRequest switch_request = {0};
  strcpy(switch_request.workspace_name, "demo-home");
  assert(device_call(service, H2_GIZCLAW_TOOL_DEVICE_FACTORY_RESET,
                     gizclaw_rpc_v1_ClientDeviceFactoryResetRequest_fields,
                     &reset, &response) == H2_GIZCLAW_RPC_ERROR_UNIMPLEMENTED);
  assert(device_call(service, H2_GIZCLAW_TOOL_RUN_WORKSPACE_SET,
                     gizclaw_rpc_v1_ClientRunWorkspaceSetRequest_fields,
                     &switch_request,
                     &response) == H2_GIZCLAW_RPC_ERROR_UNIMPLEMENTED);
  assert(tool_listed(service, H2_GIZCLAW_TOOL_AUDIOPLAYER_GET));
  assert(!tool_listed(service, H2_GIZCLAW_TOOL_DEVICE_FACTORY_RESET));
  assert(!tool_listed(service, H2_GIZCLAW_TOOL_RUN_WORKSPACE_SET));
  assert(!tool_listed(service, H2_GIZCLAW_TOOL_WIFI_SCAN));
  assert(!tool_listed(service, H2_GIZCLAW_TOOL_DEVICE_FIND));
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);

  const h2_gizclaw_vtable_t hooks = {
      .request_factory_reset = config_factory_reset,
      .request_run_workspace_set = config_run_workspace_set,
  };
  service = create_profile_service(&env);
  service->client_config.audio = &audio;
  service->client_config.model = "fixture";
  service->client_config.user = &state;
  service->client_config.vtable = &hooks;
  product_rpc_state_t product = {0};
  const h2_gizclaw_tool_handler_t declared[] = {
      {H2_GIZCLAW_TOOL_DEVICE_FIND, product_rpc, &product},
      {H2_GIZCLAW_TOOL_SOCIAL_PING, product_rpc, &product}};
  service->client_config.tool_handlers = declared;
  service->client_config.tool_handler_count = 2;
  assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);

  /* An empty Workspace name never reaches the product and reserves nothing. */
  gizclaw_rpc_v1_ClientRunWorkspaceSetRequest empty_name = {0};
  assert(device_call(service, H2_GIZCLAW_TOOL_RUN_WORKSPACE_SET,
                     gizclaw_rpc_v1_ClientRunWorkspaceSetRequest_fields,
                     &empty_name,
                     &response) == H2_GIZCLAW_RPC_ERROR_INVALID_ARGUMENT);
  assert(h2_atomic_load(&state.workspace_sets) == 0);

  /* The two deferred methods reply first: a failed reply cancels the action and
   * a successful one runs the hook exactly once afterwards. */
  reset.has_keep_network = true;
  reset.keep_network = true;
  assert(device_call(service, H2_GIZCLAW_TOOL_DEVICE_FACTORY_RESET,
                     gizclaw_rpc_v1_ClientDeviceFactoryResetRequest_fields,
                     &reset, &response) == 0);
  assert(response.on_complete && h2_atomic_load(&state.factory_resets) == 0);
  response.on_complete(response.complete_user, H2_PAL_ERR_CLOSED);
  assert(h2_atomic_load(&state.factory_resets) == 0);
  assert(device_call(service, H2_GIZCLAW_TOOL_DEVICE_FACTORY_RESET,
                     gizclaw_rpc_v1_ClientDeviceFactoryResetRequest_fields,
                     &reset, &response) == 0);
  assert(response.on_complete && h2_atomic_load(&state.factory_resets) == 0);
  response.on_complete(response.complete_user, H2_PAL_OK);
  wait_for_count(&state.factory_resets, 1);
  assert(state.keep_network);

  switch_request.has_kickoff = true;
  switch_request.kickoff = true;
  h2_pal_result_t reserved = H2_PAL_ERR_BUSY;
  for (unsigned i = 0; i < 3000 && reserved != H2_PAL_OK; ++i) {
    if (device_call(service, H2_GIZCLAW_TOOL_RUN_WORKSPACE_SET,
                    gizclaw_rpc_v1_ClientRunWorkspaceSetRequest_fields,
                    &switch_request, &response) == 0)
      reserved = H2_PAL_OK;
    else
      assert(h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u) ==
             H2_PAL_OK);
  }
  assert(reserved == H2_PAL_OK && response.on_complete);
  assert(h2_atomic_load(&state.workspace_sets) == 0);
  response.on_complete(response.complete_user, H2_PAL_OK);
  wait_for_count(&state.workspace_sets, 1);
  assert(!strcmp(state.workspace_name, "demo-home") && state.kickoff);

  assert(tool_listed(service, H2_GIZCLAW_TOOL_DEVICE_FACTORY_RESET));
  assert(tool_listed(service, H2_GIZCLAW_TOOL_RUN_WORKSPACE_SET));
  assert(tool_listed(service, H2_GIZCLAW_TOOL_DEVICE_FIND));
  assert(tool_listed(service, H2_GIZCLAW_TOOL_SOCIAL_PING));
  assert(!tool_listed(service, H2_GIZCLAW_TOOL_WIFI_SCAN));
  h2_gizclaw_test_set_telemetry_send(NULL, NULL);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_device_provider_methods_validation(void) {
  product_rpc_state_t product = {0};
  const h2_gizclaw_tool_handler_t duplicated[] = {
      {H2_GIZCLAW_TOOL_DEVICE_FIND, product_rpc, &product},
      {H2_GIZCLAW_TOOL_DEVICE_FIND, product_rpc, &product}};
  const h2_gizclaw_tool_handler_t built_in = {H2_GIZCLAW_TOOL_DEVICE_REBOOT,
                                              product_rpc, &product};
  const h2_gizclaw_tool_handler_t unknown = {(h2_gizclaw_tool_t)4242,
                                             product_rpc, &product};
  const h2_gizclaw_tool_handler_t no_callback = {H2_GIZCLAW_TOOL_DEVICE_FIND,
                                                 NULL, NULL};
  const struct {
    const h2_gizclaw_tool_handler_t* handlers;
    size_t count;
  } cases[] = {{duplicated, 2},   {&built_in, 1}, {&unknown, 1},
               {&no_callback, 1}, {NULL, 1},      {duplicated, 22}};
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    service->client_config.model = "fixture";
    service->client_config.tool_handlers = cases[i].handlers;
    service->client_config.tool_handler_count = cases[i].count;
    assert(h2_gizclaw_device_init_internal(service) == H2_PAL_ERR_INVALID_ARG);
    assert(service->device == NULL);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
  /* A headless Service installs no built-in tool, so its caller answers the
   * standard ones itself, as the E2E fixture actors do; a malformed table is
   * still refused. A device capability makes the same table product-owned. */
  const h2_gizclaw_tool_handler_t headless[] = {
      {H2_GIZCLAW_TOOL_INFO_GET, product_rpc, &product},
      {H2_GIZCLAW_TOOL_IDENTIFIERS_GET, product_rpc, &product}};
  for (int capable = 0; capable < 2; ++capable) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    service->client_config.model = capable ? "fixture" : NULL;
    service->client_config.tool_handlers = headless;
    service->client_config.tool_handler_count = 2;
    assert(h2_gizclaw_device_init_internal(service) ==
           (capable ? H2_PAL_ERR_INVALID_ARG : H2_PAL_OK));
    assert(service->device == NULL);
    service->client_config.tool_handlers = duplicated;
    assert(h2_gizclaw_device_init_internal(service) == H2_PAL_ERR_INVALID_ARG);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

static void test_audio_free_social_methods_owner_initializes(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_gizclaw_config_t client = service->client_config;
  h2_gizclaw_service_config_t config = service->config;
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  static product_rpc_state_t product;
  const h2_gizclaw_tool_handler_t handlers[] = {
      {H2_GIZCLAW_TOOL_INFO_GET, product_rpc, &product},
      {H2_GIZCLAW_TOOL_IDENTIFIERS_GET, product_rpc, &product},
      {H2_GIZCLAW_TOOL_SOCIAL_PING, product_rpc, &product}};
  static const h2_gizclaw_vtable_t protocol_only = {0};
  client.audio = NULL;
  client.vtable = NULL;
  client.tool_handlers = handlers;
  client.tool_handler_count = 3u;
  config.client_config = &client;
  service = NULL;
  /* Actual Service/device initializer accepts the headless tool table. */
  assert(h2_gizclaw_service_init(&config, &service) == H2_PAL_OK);
  assert(service != NULL && service->device == NULL);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  client.vtable = &protocol_only;
  assert(h2_gizclaw_service_init(&config, &service) == H2_PAL_ERR_INVALID_ARG);
  assert(service == NULL);
  client.tool_handlers = &handlers[2];
  client.tool_handler_count = 1u;
  assert(h2_gizclaw_service_init(&config, &service) == H2_PAL_OK);
  assert(service != NULL && service->device != NULL &&
         service->client_config.audio == NULL);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

/* An ACTIVITY observation is copied into the request, validated against the
 * server's grammar, and a rejection is logged without its value. */
#define TELEMETRY_ACTIVITY_ID "audioplayer"
#define TELEMETRY_ACTIVITY_DETAIL "Bedtime stories"
typedef struct telemetry_activity_capture {
  unsigned calls;
  bool mapped, detail_absent;
} telemetry_activity_capture_t;
static int telemetry_activity_send(void* user,
                                   const gzc_telemetry_frame_t* frame) {
  telemetry_activity_capture_t* capture = user;
  ++capture->calls;
  const gzc_telemetry_observation_t* observation = &frame->observations[0];
  capture->mapped =
      frame->observation_count == 1u &&
      observation->kind == GZC_TELEMETRY_OBSERVATION_ACTIVITY &&
      observation->activity.activity.len == strlen(TELEMETRY_ACTIVITY_ID) &&
      memcmp(observation->activity.activity.data, TELEMETRY_ACTIVITY_ID,
             strlen(TELEMETRY_ACTIVITY_ID)) == 0;
  if (capture->detail_absent)
    capture->mapped = capture->mapped && !observation->activity.has_detail;
  else
    capture->mapped =
        capture->mapped && observation->activity.has_detail &&
        observation->activity.detail.len == strlen(TELEMETRY_ACTIVITY_DETAIL) &&
        memcmp(observation->activity.detail.data, TELEMETRY_ACTIVITY_DETAIL,
               strlen(TELEMETRY_ACTIVITY_DETAIL)) == 0;
  return GZC_OK;
}

static int telemetry_firmware_send(void* user,
                                   const gzc_telemetry_frame_t* frame) {
  telemetry_activity_capture_t* capture = user;
  ++capture->calls;
  const gzc_telemetry_system_t* system = &frame->observations[0].system;
  capture->mapped =
      frame->observation_count == 1u &&
      frame->observations[0].kind == GZC_TELEMETRY_OBSERVATION_SYSTEM &&
      system->has_firmware_version && system->firmware_version.len == 10u &&
      memcmp(system->firmware_version.data, "1.4.2+h106", 10u) == 0;
  return GZC_OK;
}

typedef struct activity_log_capture {
  /* When set, only lines containing it are counted and kept: a started
   * Service's own workers may log concurrently. Leaks are checked on all. */
  const char* match;
  unsigned calls;
  bool leaked;
  bool truncated;
  h2_pal_log_level_t level;
  char last[H2_PAL_LOG_MESSAGE_MAX];
} activity_log_capture_t;
static int activity_capture_log(void* user, h2_pal_log_level_t level,
                                const char* scope, const char* message) {
  activity_log_capture_t* capture = user;
  (void)scope;
  if (strstr(message, TELEMETRY_ACTIVITY_DETAIL) ||
      strstr(message, TELEMETRY_ACTIVITY_ID))
    capture->leaked = true;
  if (capture->match != NULL && strstr(message, capture->match) == NULL)
    return H2_PAL_OK;
  capture->level = level;
  ++capture->calls;
  int written = snprintf(capture->last, sizeof(capture->last), "%s", message);
  capture->truncated = written < 0 || (size_t)written >= sizeof(capture->last);
  return H2_PAL_OK;
}

static void test_req_telemetry_activity(void) {
  static const h2_pal_time_vtable_t vtable = {
      .get_monotonic_ms = fake_req_clock,
      .get_wall_ms = fake_valid_wall,
      .get_wall_status = fake_valid_wall_status};
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  const h2_pal_time_api_t time = {.user = &env, .vtable = &vtable};
  activity_log_capture_t log_capture = {.match = "telemetry activity rejected"};
  static const h2_pal_log_vtable_t log_vtable = {.write = activity_capture_log};
  const h2_pal_log_api_t log = {.user = &log_capture, .vtable = &log_vtable};
  service->client_config.time = &time;
  service->client_config.log = &log;
  env.rpc_result = H2_PAL_OK;
  telemetry_activity_capture_t capture = {0};
  h2_gizclaw_test_set_telemetry_send(telemetry_activity_send, &capture);

  char id[] = TELEMETRY_ACTIVITY_ID;
  char detail[] = TELEMETRY_ACTIVITY_DETAIL;
  h2_gizclaw_telemetry_observation_t observation = {
      .kind = H2_GIZCLAW_TELEMETRY_ACTIVITY,
      .value.activity = {.activity = {id, sizeof(id) - 1u},
                         .has_detail = true,
                         .detail = {detail, sizeof(detail) - 1u}},
  };
  const h2_gizclaw_telemetry_frame_t frame = {
      .sequence = 4u, .observations = &observation, .observation_count = 1u};
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_telemetry_send(service, 1u, &frame, 30u,
                                              &request) == H2_PAL_OK);
  /* The request owns its copy, so mutating the borrowed spans changes nothing.
   */
  id[0] = 'X';
  detail[0] = 'X';
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
  assert(h2_gizclaw_resp_parse_telemetry_send(request) == H2_PAL_OK);
  h2_gizclaw_req_release(request);
  assert(capture.calls == 1u && capture.mapped);
  id[0] = TELEMETRY_ACTIVITY_ID[0];
  detail[0] = TELEMETRY_ACTIVITY_DETAIL[0];

  /* An empty detail span is the same as an unset detail: nothing is encoded,
   * which is how a new activity clears the previous detail. */
  capture = (telemetry_activity_capture_t){.detail_absent = true};
  observation.value.activity.detail = (h2_gizclaw_str_t){0};
  assert(h2_gizclaw_rpc_telemetry_send(service, &frame, 30u) == H2_PAL_OK);
  assert(capture.calls == 1u && capture.mapped);
  observation.value.activity.has_detail = false;
  capture = (telemetry_activity_capture_t){.detail_absent = true};
  assert(h2_gizclaw_rpc_telemetry_send(service, &frame, 30u) == H2_PAL_OK);
  assert(capture.calls == 1u && capture.mapped);

  /* Every malformed id or detail is rejected before the wire, and each
   * rejection logs the field and its length but never the value. */
  char long_id[H2_GIZCLAW_TELEMETRY_ACTIVITY_ID_MAX + 2];
  memset(long_id, 'a', sizeof(long_id) - 1u);
  long_id[sizeof(long_id) - 1u] = '\0';
  char long_detail[H2_GIZCLAW_TELEMETRY_ACTIVITY_DETAIL_MAX + 2];
  memset(long_detail, 'd', sizeof(long_detail) - 1u);
  long_detail[sizeof(long_detail) - 1u] = '\0';
  const struct {
    const char* field;
    h2_gizclaw_telemetry_activity_t value;
  } rejected[] = {
      {"activity", {.activity = {NULL, 0u}}},
      {"activity", {.activity = {"", 0u}}},
      {"activity", {.activity = {long_id, sizeof(long_id) - 1u}}},
      {"activity", {.activity = {"_chat", 5u}}},
      {"activity", {.activity = {".chat", 5u}}},
      {"activity", {.activity = {"-chat", 5u}}},
      {"activity", {.activity = {"Chat", 4u}}},
      {"activity", {.activity = {"my chat", 7u}}},
      {"activity", {.activity = {"chat\0x", 6u}}},
      {"detail",
       {.activity = {TELEMETRY_ACTIVITY_ID, strlen(TELEMETRY_ACTIVITY_ID)},
        .has_detail = true,
        .detail = {long_detail, sizeof(long_detail) - 1u}}},
  };
  for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); ++i) {
    const h2_gizclaw_telemetry_observation_t bad = {
        .kind = H2_GIZCLAW_TELEMETRY_ACTIVITY,
        .value.activity = rejected[i].value};
    const h2_gizclaw_telemetry_frame_t bad_frame = {
        .sequence = 5u, .observations = &bad, .observation_count = 1u};
    log_capture.calls = 0u;
    h2_gizclaw_req_t* rejected_request = (h2_gizclaw_req_t*)1;
    assert(h2_gizclaw_req_create_telemetry_send(service, 1u, &bad_frame, 30u,
                                                &rejected_request) ==
           H2_PAL_ERR_INVALID_ARG);
    assert(rejected_request == NULL && capture.calls == 1u);
    assert(log_capture.calls == 1u && !log_capture.leaked);
    char expected[64];
    (void)snprintf(expected, sizeof(expected), "field=%s", rejected[i].field);
    assert(strstr(log_capture.last, "telemetry activity rejected"));
    assert(strstr(log_capture.last, expected));
  }

  /* SystemObservation.firmware_version now lands in PeerStatus, so the mapped
   * frame must carry it. */
  h2_gizclaw_test_set_telemetry_send(telemetry_firmware_send, &capture);
  const h2_gizclaw_telemetry_observation_t system = {
      .kind = H2_GIZCLAW_TELEMETRY_SYSTEM,
      .value.system = {.has_firmware_version = true,
                       .firmware_version = {"1.4.2+h106", 10u}},
  };
  const h2_gizclaw_telemetry_frame_t system_frame = {
      .sequence = 6u, .observations = &system, .observation_count = 1u};
  capture = (telemetry_activity_capture_t){0};
  assert(h2_gizclaw_rpc_telemetry_send(service, &system_frame, 30u) ==
         H2_PAL_OK);
  assert(capture.calls == 1u && capture.mapped);

  h2_gizclaw_test_set_telemetry_send(NULL, NULL);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_deinit_refusal_names_holders_once(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  activity_log_capture_t log_capture = {0};
  static const h2_pal_log_vtable_t log_vtable = {.write = activity_capture_log};
  const h2_pal_log_api_t log = {.user = &log_capture, .vtable = &log_vtable};
  service->client_config.log = &log;

  /* A refusal names every holder; owners retry each loop, so the same state
   * is logged once. */
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
  assert(log_capture.calls == 1u);
  assert(log_capture.level == H2_PAL_LOG_WARN);
  assert(strstr(log_capture.last, "stage=service_deinit_blocked stopped=0") !=
         NULL);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
  assert(log_capture.calls == 1u);

  /* A new holder is a new state and is logged again. */
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_profile_get(service, 2, 1234, &request) ==
         H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
  assert(log_capture.calls == 2u);
  assert(strstr(log_capture.last, "refs=0/1/0/0") != NULL);
  /* Distinct values preserve the documented caller/request/track/downlink
   * ordering in the compact record. */
  service->caller_reference_count = 11u;
  service->pcm_track_refs = 22u;
  service->downlink_refs = 33u;
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
  assert(log_capture.calls == 3u);
  assert(strstr(log_capture.last, "refs=11/1/22/33") != NULL);
  /* Large counters must not truncate the final holder fields. */
  service->active_count = SIZE_MAX;
  service->caller_reference_count = SIZE_MAX;
  service->request_reference_count = SIZE_MAX;
  service->pcm_track_refs = SIZE_MAX;
  service->downlink_refs = SIZE_MAX;
  service->queued_event_count = SIZE_MAX;
  service->dispatch_item_count = SIZE_MAX;
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
  assert(log_capture.calls == 4u);
  assert(!log_capture.truncated);
  char expected[H2_PAL_LOG_MESSAGE_MAX];
  int expected_size = snprintf(
      expected, sizeof(expected),
      "stage=service_deinit_blocked stopped=0 dispatch=0 active=%zu "
      "refs=%zu/%zu/%zu/%zu unset=0 queued=%zu items=%zu "
      "terminal=0/0 attached=0/0",
      SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX);
  assert(expected_size > 0 && (size_t)expected_size < sizeof(expected));
  assert(strcmp(log_capture.last, expected) == 0);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
  assert(log_capture.calls == 4u);
  service->active_count = 0u;
  service->caller_reference_count = 0u;
  service->request_reference_count = 1u;
  service->pcm_track_refs = 0u;
  service->downlink_refs = 0u;
  service->queued_event_count = 0u;
  service->dispatch_item_count = 0u;
  h2_gizclaw_req_release(request);

  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static h2_pal_result_t ota_random_failure(void* user, uint8_t* out,
                                          size_t len) {
  (void)user;
  (void)out;
  (void)len;
  return H2_PAL_ERR_IO;
}
static h2_pal_result_t ota_unreached_begin(
    void* user, const h2_gizclaw_firmware_t* firmware, const char* id) {
  (void)user;
  (void)firmware;
  (void)id;
  assert(false);
  return H2_PAL_ERR_IO;
}
static h2_pal_result_t ota_unreached_write(void* user, const uint8_t* data,
                                           size_t len) {
  (void)user;
  (void)data;
  (void)len;
  assert(false);
  return H2_PAL_ERR_IO;
}
static h2_pal_result_t ota_unreached_finish(void* user) {
  (void)user;
  assert(false);
  return H2_PAL_ERR_IO;
}
static void ota_unreached_abort(void* user) {
  (void)user;
  assert(false);
}

/* client.identifiers.get: TAC/serial split, validation and privacy. */
typedef struct identifiers_facts {
  h2_gizclaw_device_facts_t facts;
  h2_pal_result_t result;
  unsigned calls;
} identifiers_facts_t;
static h2_pal_result_t identifiers_get_facts(void* user,
                                             h2_gizclaw_device_facts_t* out) {
  identifiers_facts_t* state = user;
  ++state->calls;
  if (state->result != H2_PAL_OK) return state->result;
  *out = state->facts;
  /* Facts are copied out by value: the library must retain no pointer into
   * provider storage, so scribbling it here cannot change the reply. */
  memset(&state->facts, 0xA5, sizeof(state->facts));
  return H2_PAL_OK;
}
typedef struct identifiers_capture {
  size_t count;
  char sn[32];
  char name[4][32];
  char tac[4][32];
  char serial[4][32];
} identifiers_capture_t;
static bool identifiers_string_decode(pb_istream_t* stream,
                                      const pb_field_t* field, void** arg) {
  (void)field;
  char* out = *arg;
  size_t len = stream->bytes_left;
  if (len >= 32u) return false;
  if (!pb_read(stream, (pb_byte_t*)out, len)) return false;
  out[len] = '\0';
  return true;
}
static bool identifiers_imei_decode(pb_istream_t* stream,
                                    const pb_field_t* field, void** arg) {
  (void)field;
  identifiers_capture_t* capture = *arg;
  if (capture->count >= 4u) return false;
  gizclaw_rpc_v1_PeerIMEI item = gizclaw_rpc_v1_PeerIMEI_init_zero;
  item.name.funcs.decode = identifiers_string_decode;
  item.name.arg = capture->name[capture->count];
  item.tac.funcs.decode = identifiers_string_decode;
  item.tac.arg = capture->tac[capture->count];
  item.serial.funcs.decode = identifiers_string_decode;
  item.serial.arg = capture->serial[capture->count];
  if (!pb_decode(stream, gizclaw_rpc_v1_PeerIMEI_fields, &item)) return false;
  ++capture->count;
  return true;
}
static void identifiers_decode(
    const h2_gizclaw_rpc_provider_response_t* response,
    identifiers_capture_t* capture) {
  memset(capture, 0, sizeof(*capture));
  gizclaw_rpc_v1_ClientGetIdentifiersResponse reply =
      gizclaw_rpc_v1_ClientGetIdentifiersResponse_init_zero;
  reply.value.sn.funcs.decode = identifiers_string_decode;
  reply.value.sn.arg = capture->sn;
  reply.value.imeis.funcs.decode = identifiers_imei_decode;
  reply.value.imeis.arg = capture;
  pb_istream_t input =
      pb_istream_from_buffer(response->payload.data, response->payload.len);
  assert(pb_decode(&input, gizclaw_rpc_v1_ClientGetIdentifiersResponse_fields,
                   &reply));
  assert(reply.has_value);
}
typedef struct identifiers_log_capture {
  unsigned calls;
  bool leaked;
} identifiers_log_capture_t;
static int identifiers_capture_log(void* user, h2_pal_log_level_t level,
                                   const char* scope, const char* message) {
  identifiers_log_capture_t* capture = user;
  (void)level;
  (void)scope;
  ++capture->calls;
  if (strstr(message, "123456780000001") || strstr(message, "356789012345670"))
    capture->leaked = true;
  return H2_PAL_OK;
}
static void identifiers_case(identifiers_facts_t* facts, bool with_vtable,
                             int expected_code,
                             identifiers_capture_t* capture) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  identifiers_log_capture_t log_capture = {0};
  static const h2_pal_log_vtable_t log_vtable = {.write =
                                                     identifiers_capture_log};
  const h2_pal_log_api_t log = {.user = &log_capture, .vtable = &log_vtable};
  const h2_gizclaw_vtable_t operations = {.get_facts = identifiers_get_facts};
  service->client_config.log = &log;
  service->client_config.serial = "SN-FIXTURE";
  service->client_config.user = facts;
  if (with_vtable) service->client_config.vtable = &operations;
  assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_rpc_provider_response_t response;
  gizclaw_rpc_v1_ClientGetIdentifiersRequest request = {0};
  assert(device_call(service, H2_GIZCLAW_TOOL_IDENTIFIERS_GET,
                     gizclaw_rpc_v1_ClientGetIdentifiersRequest_fields,
                     &request, &response) == expected_code);
  if (expected_code == 0)
    identifiers_decode(&response, capture);
  else
    memset(capture, 0, sizeof(*capture));
  assert(log_capture.calls > 0u && !log_capture.leaked);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}
static void test_device_identifiers_imeis(void) {
  identifiers_capture_t capture;
  /* No vtable: sn only. */
  identifiers_facts_t none = {0};
  identifiers_case(&none, false, 0, &capture);
  assert(!strcmp(capture.sn, "SN-FIXTURE") && capture.count == 0u);
  assert(none.calls == 0u);
  /* Vtable reporting no cached IMEI: sn only. */
  identifiers_facts_t empty = {.facts = {.has_charging = true}};
  identifiers_case(&empty, true, 0, &capture);
  assert(!strcmp(capture.sn, "SN-FIXTURE") && capture.count == 0u);
  assert(empty.calls == 1u);
  /* One IMEI splits into TAC (first 8) and serial (last 7). */
  identifiers_facts_t single = {.facts = {.imei_count = 1u}};
  strcpy(single.facts.imeis[0].digits, "123456780000001");
  identifiers_case(&single, true, 0, &capture);
  assert(!strcmp(capture.sn, "SN-FIXTURE") && capture.count == 1u);
  assert(!strcmp(capture.tac[0], "12345678"));
  assert(!strcmp(capture.serial[0], "0000001"));
  assert(capture.name[0][0] == '\0');
  assert(single.calls == 1u);
  /* Two IMEIs keep facts order and carry their optional slot names. */
  identifiers_facts_t pair = {.facts = {.imei_count = 2u}};
  strcpy(pair.facts.imeis[0].digits, "123456780000001");
  strcpy(pair.facts.imeis[0].name, "modem-a");
  strcpy(pair.facts.imeis[1].digits, "356789012345670");
  strcpy(pair.facts.imeis[1].name, "modem-b");
  identifiers_case(&pair, true, 0, &capture);
  assert(capture.count == 2u);
  assert(!strcmp(capture.tac[0], "12345678") &&
         !strcmp(capture.serial[0], "0000001") &&
         !strcmp(capture.name[0], "modem-a"));
  assert(!strcmp(capture.tac[1], "35678901") &&
         !strcmp(capture.serial[1], "2345670") &&
         !strcmp(capture.name[1], "modem-b"));
  /* 14 digits, a non-digit and an overlong slot name all fail the whole reply.
   */
  identifiers_facts_t short_imei = {.facts = {.imei_count = 1u}};
  strcpy(short_imei.facts.imeis[0].digits, "12345678000001");
  identifiers_case(&short_imei, true, H2_GIZCLAW_RPC_ERROR_INVALID_ARGUMENT,
                   &capture);
  identifiers_facts_t alpha = {.facts = {.imei_count = 1u}};
  strcpy(alpha.facts.imeis[0].digits, "1234567800000A1");
  identifiers_case(&alpha, true, H2_GIZCLAW_RPC_ERROR_INVALID_ARGUMENT,
                   &capture);
  identifiers_facts_t long_name = {.facts = {.imei_count = 1u}};
  strcpy(long_name.facts.imeis[0].digits, "123456780000001");
  memset(long_name.facts.imeis[0].name, 'x',
         sizeof(long_name.facts.imeis[0].name));
  identifiers_case(&long_name, true, H2_GIZCLAW_RPC_ERROR_INVALID_ARGUMENT,
                   &capture);
  /* Second IMEI invalid: no partial list is sent. */
  identifiers_facts_t partial = {.facts = {.imei_count = 2u}};
  strcpy(partial.facts.imeis[0].digits, "123456780000001");
  strcpy(partial.facts.imeis[1].digits, "35678901234567");
  identifiers_case(&partial, true, H2_GIZCLAW_RPC_ERROR_INVALID_ARGUMENT,
                   &capture);
  /* More slots than the contract allows is a format error, not a truncation. */
  identifiers_facts_t overflow = {
      .facts = {.imei_count = H2_GIZCLAW_DEVICE_IMEI_MAX + 1u}};
  strcpy(overflow.facts.imeis[0].digits, "123456780000001");
  strcpy(overflow.facts.imeis[1].digits, "356789012345670");
  identifiers_case(&overflow, true, H2_GIZCLAW_RPC_ERROR_INVALID_ARGUMENT,
                   &capture);
  /* get_facts failure degrades to sn only rather than failing the RPC. */
  identifiers_facts_t failing = {.facts = {.imei_count = 1u},
                                 .result = H2_PAL_ERR_IO};
  strcpy(failing.facts.imeis[0].digits, "123456780000001");
  identifiers_case(&failing, true, 0, &capture);
  assert(!strcmp(capture.sn, "SN-FIXTURE") && capture.count == 0u);
}
static void test_ota_status_before_stage_failure(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  const h2_pal_crypto_vtable_t crypto_ops = {.random = ota_random_failure};
  const h2_pal_crypto_api_t crypto = {.vtable = &crypto_ops};
  const h2_pal_http_api_t http = {0};
  const h2_gizclaw_vtable_t operations = {
      .ota_begin = ota_unreached_begin,
      .ota_write = ota_unreached_write,
      .ota_finish = ota_unreached_finish,
      .ota_activate = ota_unreached_finish,
      .ota_abort = ota_unreached_abort,
  };
  service->client_config.crypto = &crypto;
  service->client_config.http = &http;
  service->client_config.vtable = &operations;
  assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_ota_status_t status;
  assert(h2_gizclaw_ota_get_status(service, &status) == H2_PAL_OK);
  assert(status.phase == H2_GIZCLAW_OTA_IDLE);
  assert(h2_gizclaw_ota_start(service, 3, (h2_gizclaw_str_t){0}) == H2_PAL_OK);
  for (unsigned i = 0; i < 3000; ++i) {
    assert(h2_gizclaw_ota_get_status(service, &status) == H2_PAL_OK);
    if (status.phase == H2_GIZCLAW_OTA_FAILED) break;
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  assert(status.phase == H2_GIZCLAW_OTA_FAILED &&
         status.result == H2_PAL_ERR_IO);
  assert(h2_gizclaw_ota_get_status(NULL, &status) == H2_PAL_ERR_INVALID_ARG);
  assert(status.phase == H2_GIZCLAW_OTA_IDLE && status.result == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_async_rpc_test_set_ops(NULL);
}

/* Hold activation open so RUNNING cannot pass only because of scheduler timing.
 */
typedef struct {
  unsigned step;
  h2_atomic_bool_t activating;
  h2_atomic_bool_t release_activation;
} ota_success_state_t;

static void ota_success_state_atomics_init(ota_success_state_t* value) {
  assert(h2_atomic_bool_init(&value->activating, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->release_activation, 0) == H2_ATOMIC_OK);
}

static h2_pal_result_t ota_success_random(void* user, uint8_t* out,
                                          size_t len) {
  (void)user;
  memset(out, 0x12, len);
  return H2_PAL_OK;
}
static h2_pal_result_t ota_success_begin(void* user,
                                         const h2_gizclaw_firmware_t* firmware,
                                         const char* id) {
  ota_success_state_t* state = user;
  assert(state->step++ == 0 && firmware->size == 4);
  assert(!strcmp(id, "12121212121212121212121212121212"));
  return H2_PAL_OK;
}
static h2_pal_result_t ota_success_write(void* user, const uint8_t* data,
                                         size_t len) {
  ota_success_state_t* state = user;
  assert(state->step++ == 1 && len == 4 && !memcmp(data, "test", 4));
  return H2_PAL_OK;
}
static h2_pal_result_t ota_success_finish(void* user) {
  assert(((ota_success_state_t*)user)->step++ == 2);
  return H2_PAL_OK;
}
static h2_pal_result_t ota_success_activate(void* user) {
  ota_success_state_t* state = user;
  assert(state->step++ == 3);
  h2_atomic_store(&state->activating, true);
  for (unsigned i = 0; i < 3000 && !h2_atomic_load(&state->release_activation);
       ++i)
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  assert(h2_atomic_load(&state->release_activation));
  return H2_PAL_OK;
}
static int ota_success_http(void* user, const h2_pal_http_request_t* request,
                            h2_pal_http_response_t* response) {
  (void)user;
  assert(request->read_cb);
  /* A short RPC connection budget must not truncate a large OTA transfer. */
  assert(request->timeout_ms == 600000);
  assert(request->cancel_cb && !request->cancel_cb(request->cancel_user));
  response->status_code = 200;
  response->content_length = 4;
  return request->read_cb(request->user, request, (const uint8_t*)"test", 4, 4,
                          0);
}
static int ota_success_telemetry(void* user,
                                 const gzc_telemetry_ota_frame_t* frame) {
  (void)user;
  /* H2_GIZCLAW_OTA_STAGED is a local snapshot phase, not a wire event.
   * The telemetry enum has STARTED/DOWNLOADING/SUCCEEDED/FAILED only;
   * update_firmware() emits no terminal telemetry on successful staging.
   * Keep rejecting SUCCEEDED until a product verifies the new image at boot. */
  assert(frame->ota.state == GZC_OTA_STATE_STARTED ||
         frame->ota.state == GZC_OTA_STATE_DOWNLOADING);
  return GZC_OK;
}
static void test_ota_status_successful_stage(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  ota_success_state_t state = {0};
  ota_success_state_atomics_init(&state);
  gizclaw_rpc_v1_FirmwareGetRequest params = {.channel = 3};
  uint8_t input[6], payload[4096];
  pb_ostream_t encoded = pb_ostream_from_buffer(input, sizeof(input));
  assert(
      pb_encode(&encoded, gizclaw_rpc_v1_FirmwareGetRequest_fields, &params));
  env.expected_method = H2_GIZCLAW_RPC_SERVER_FIRMWARE_GET;
  env.expected_payload = input;
  env.expected_payload_len = encoded.bytes_written;
  gizclaw_rpc_v1_FirmwareGetResponse message =
      gizclaw_rpc_v1_FirmwareGetResponse_init_zero;
  message.channel = params.channel;
  message.size = 4;
  strcpy(message.url, "https://firmware.invalid/test");
  strcpy(message.sha256,
         "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08");
  encoded = pb_ostream_from_buffer(payload, sizeof(payload));
  assert(
      pb_encode(&encoded, gizclaw_rpc_v1_FirmwareGetResponse_fields, &message));
  env.response_payload = payload;
  env.response_payload_len = encoded.bytes_written;
  const h2_pal_crypto_vtable_t crypto_ops = {.random = ota_success_random};
  const h2_pal_crypto_api_t crypto = {.vtable = &crypto_ops};
  const h2_pal_http_vtable_t http_ops = {.request = ota_success_http};
  const h2_pal_http_api_t http = {.vtable = &http_ops};
  const h2_gizclaw_vtable_t operations = {
      .ota_begin = ota_success_begin,
      .ota_write = ota_success_write,
      .ota_finish = ota_success_finish,
      .ota_activate = ota_success_activate,
      .ota_abort = ota_unreached_abort,
  };
  service->client_config.user = &state;
  service->client_config.connect_timeout_ms = 1234;
  service->client_config.crypto = &crypto;
  service->client_config.http = &http;
  service->client_config.vtable = &operations;
  h2_gizclaw_test_set_ota_send(ota_success_telemetry, NULL);
  assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_ota_status_t status;
  assert(h2_gizclaw_ota_get_status(service, &status) == H2_PAL_OK);
  assert(status.phase == H2_GIZCLAW_OTA_IDLE && status.result == H2_PAL_OK);
  assert(h2_gizclaw_ota_start(service, 3, (h2_gizclaw_str_t){0}) == H2_PAL_OK);
  for (unsigned i = 0; i < 3000 && !h2_atomic_load(&state.activating); ++i)
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  assert(h2_atomic_load(&state.activating));
  assert(h2_gizclaw_ota_get_status(service, &status) == H2_PAL_OK);
  assert(status.phase == H2_GIZCLAW_OTA_RUNNING && status.result == H2_PAL_OK);
  h2_atomic_store(&state.release_activation, true);
  for (unsigned i = 0; i < 3000; ++i) {
    assert(h2_gizclaw_ota_get_status(service, &status) == H2_PAL_OK);
    if (status.phase == H2_GIZCLAW_OTA_STAGED) break;
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  assert(status.phase == H2_GIZCLAW_OTA_STAGED && status.result == H2_PAL_OK);
  assert(state.step == 4);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_test_set_ota_send(NULL, NULL);
  h2_gizclaw_async_rpc_test_set_ops(NULL);
}

static int ota_telemetry_capture(void* user,
                                 const gzc_telemetry_ota_frame_t* frame) {
  (void)user;
  assert(frame->sequence == 19 && frame->ota.state == GZC_OTA_STATE_FAILED);
  assert(frame->ota.update_id.len == 7 &&
         !memcmp(frame->ota.update_id.data, "attempt", 7));
  assert(frame->ota.has_error_message && frame->ota.error_message.len == 512);
  for (size_t i = 0; i < 512; ++i)
    assert(frame->ota.error_message.data[i] == 'x');
  return GZC_ERR_WOULD_BLOCK;
}
typedef struct player_error_telemetry_state {
  pthread_mutex_t mutex;
  bool block_http;
  unsigned error_frames;
  unsigned stopped_frames;
  unsigned buffering_frames;
  bool invalid_non_error;
} player_error_telemetry_state_t;

static int player_error_http(void* user, const h2_pal_http_request_t* request,
                             h2_pal_http_response_t* response) {
  player_error_telemetry_state_t* state = user;
  memset(response, 0, sizeof(*response));
  for (unsigned i = 0; i < 3000; ++i) {
    pthread_mutex_lock(&state->mutex);
    const bool block = state->block_http;
    pthread_mutex_unlock(&state->mutex);
    if (!block) break;
    if (request->cancel_cb && request->cancel_cb(request->cancel_user))
      return H2_PAL_ERR_CLOSED;
    (void)h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  return H2_PAL_ERR_IO;
}

static void player_error_http_free(void* user,
                                   h2_pal_http_response_t* response) {
  (void)user;
  (void)response;
}

static int player_error_telemetry_capture(void* user,
                                          const gzc_telemetry_frame_t* frame) {
  player_error_telemetry_state_t* state = user;
  assert(frame->observation_count == 1);
  assert(frame->observations[0].kind == GZC_TELEMETRY_OBSERVATION_AUDIOPLAYER);
  const gzc_telemetry_audioplayer_t* p = &frame->observations[0].audioplayer;
  const bool is_error = p->state.len == 5 && !memcmp(p->state.data, "error", 5);
  const bool is_stopped =
      p->state.len == 7 && !memcmp(p->state.data, "stopped", 7);
  const bool is_buffering =
      p->state.len == 9 && !memcmp(p->state.data, "buffering", 9);
  pthread_mutex_lock(&state->mutex);
  if (is_error) {
    assert(p->has_error_code && p->error_code.len > 4 &&
           !memcmp(p->error_code.data, "pal:", 4));
    assert(p->has_error_message && p->error_message.len == 21 &&
           !memcmp(p->error_message.data, "audio playback failed", 21));
    ++state->error_frames;
  } else {
    if (p->has_error_code || p->has_error_message)
      state->invalid_non_error = true;
    if (is_stopped) ++state->stopped_frames;
    if (is_buffering) ++state->buffering_frames;
  }
  pthread_mutex_unlock(&state->mutex);
  return GZC_OK;
}

static void wait_player_error_frame(player_error_telemetry_state_t* state,
                                    const unsigned* counter, unsigned target) {
  for (unsigned i = 0; i < 3000; ++i) {
    pthread_mutex_lock(&state->mutex);
    const unsigned value = *counter;
    const bool invalid = state->invalid_non_error;
    pthread_mutex_unlock(&state->mutex);
    assert(!invalid);
    if (value >= target) return;
    (void)h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  assert(!"timed out waiting for audioplayer telemetry frame");
}

static void test_device_audioplayer_error_telemetry(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);

  /* Validate client-side audioplayer telemetry invariants against the server
   * contract before sending. */
  const char* non_error_states[] = {"stopped", "buffering", "playing", "ended"};
  for (size_t i = 0; i < sizeof(non_error_states) / sizeof(non_error_states[0]);
       ++i) {
    const bool active = !strcmp(non_error_states[i], "buffering") ||
                        !strcmp(non_error_states[i], "playing");
    h2_gizclaw_telemetry_observation_t obs = {
        .kind = H2_GIZCLAW_TELEMETRY_AUDIOPLAYER,
        .value.audioplayer = {
            .state = device_span(non_error_states[i]),
            .repeat = device_span("off"),
            .has_current_index = active,
            .current_index = 0u,
            .playlist_length = active ? 1u : 0u,
        }};
    h2_gizclaw_telemetry_frame_t frame = {
        .sequence = 1u, .observations = &obs, .observation_count = 1u};
    h2_gizclaw_req_t* req = NULL;
    assert(h2_gizclaw_req_create_telemetry_send(service, 0, &frame, 1000,
                                                &req) == H2_PAL_OK);
    h2_gizclaw_req_release(req);

    obs.value.audioplayer.has_error_code = true;
    obs.value.audioplayer.error_code = device_span("pal:-1");
    assert(h2_gizclaw_req_create_telemetry_send(
               service, 0, &frame, 1000, &req) == H2_PAL_ERR_INVALID_ARG);
    obs.value.audioplayer.error_code = (h2_gizclaw_str_t){0};
    assert(h2_gizclaw_req_create_telemetry_send(
               service, 0, &frame, 1000, &req) == H2_PAL_ERR_INVALID_ARG);

    obs.value.audioplayer.has_error_code = false;
    obs.value.audioplayer.has_error_message = true;
    obs.value.audioplayer.error_message = device_span("audio playback failed");
    assert(h2_gizclaw_req_create_telemetry_send(
               service, 0, &frame, 1000, &req) == H2_PAL_ERR_INVALID_ARG);
  }
  {
    h2_gizclaw_telemetry_observation_t obs = {
        .kind = H2_GIZCLAW_TELEMETRY_AUDIOPLAYER,
        .value.audioplayer = {
            .state = device_span("error"),
            .repeat = device_span("off"),
            .has_error_code = true,
            .error_code = device_span("pal:-1"),
            .has_error_message = true,
            .error_message = device_span("audio playback failed"),
        }};
    h2_gizclaw_telemetry_frame_t frame = {
        .sequence = 2u, .observations = &obs, .observation_count = 1u};
    h2_gizclaw_req_t* req = NULL;
    assert(h2_gizclaw_req_create_telemetry_send(service, 0, &frame, 1000,
                                                &req) == H2_PAL_OK);
    h2_gizclaw_req_release(req);

    obs.value.audioplayer.state = device_span("paused");
    obs.value.audioplayer.has_error_code = false;
    obs.value.audioplayer.has_error_message = false;
    assert(h2_gizclaw_req_create_telemetry_send(
               service, 0, &frame, 1000, &req) == H2_PAL_ERR_INVALID_ARG);

    obs.value.audioplayer.state = device_span("stopped");
    obs.value.audioplayer.repeat = device_span("mix");
    assert(h2_gizclaw_req_create_telemetry_send(
               service, 0, &frame, 1000, &req) == H2_PAL_ERR_INVALID_ARG);

    obs.value.audioplayer.repeat = device_span("off");
    obs.value.audioplayer.state = device_span("playing");
    obs.value.audioplayer.has_current_index = false;
    assert(h2_gizclaw_req_create_telemetry_send(
               service, 0, &frame, 1000, &req) == H2_PAL_ERR_INVALID_ARG);

    obs.value.audioplayer.has_current_index = true;
    obs.value.audioplayer.playlist_length = 1u;
    obs.value.audioplayer.has_duration_ms = true;
    obs.value.audioplayer.duration_ms = 100u;
    obs.value.audioplayer.position_ms = 101u;
    assert(h2_gizclaw_req_create_telemetry_send(
               service, 0, &frame, 1000, &req) == H2_PAL_ERR_INVALID_ARG);

    obs.value.audioplayer.position_ms = (1ull << 53);
    obs.value.audioplayer.duration_ms = (1ull << 53);
    assert(h2_gizclaw_req_create_telemetry_send(
               service, 0, &frame, 1000, &req) == H2_PAL_ERR_INVALID_ARG);
  }

  /* Verify device_worker transitions preserve error details only in "error"
   * and clear them on local stop, audioplayer.stop RPC, and audioplayer.play
   * RPC so telemetry and status replies never attach stale error details. */
  player_error_telemetry_state_t state = {0};
  assert(pthread_mutex_init(&state.mutex, NULL) == 0);
  const h2_pal_http_vtable_t hv = {.request = player_error_http,
                                   .response_free = player_error_http_free};
  const h2_pal_http_api_t http = {.user = &state, .vtable = &hv};
  const h2_pal_audio_vtable_t av = {.get_info = seek_audio_info,
                                    .start_speaker = seek_speaker};
  const h2_pal_audio_api_t audio = {.user = &state, .vtable = &av};
  service->client_config.audio = &audio;
  service->client_config.http = &http;
  assert(h2_gizclaw_device_init_internal(service) == H2_PAL_OK);
  h2_gizclaw_test_set_telemetry_send(player_error_telemetry_capture, &state);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);

  const char* url = "https://example.test/fail.ogg";
  unsigned expected_error = 1u;
  unsigned expected_stopped = 1u;
  unsigned expected_buffering = 0u;
  assert(h2_gizclaw_player_play(service, device_span(url)) == H2_PAL_OK);
  wait_player_error_frame(&state, &state.error_frames, expected_error);

  h2_gizclaw_player_status_t local = {0};
  assert(h2_gizclaw_player_get_status(service, &local) == H2_PAL_OK);
  assert(!strcmp(local.state, "error") &&
         !strncmp(local.error_code, "pal:", 4) &&
         !strcmp(local.error_message, "audio playback failed"));
  gizclaw_rpc_v1_AudioPlayerStatus status = device_player_status(service);
  assert(!strcmp(status.state, "error") && status.has_error_code &&
         status.has_error_message && !strncmp(status.error_code, "pal:", 4) &&
         !strcmp(status.error_message, "audio playback failed"));

  /* H106 closes playback with h2_gizclaw_player_stop() after seeing "error". */
  pthread_mutex_lock(&state.mutex);
  expected_stopped = state.stopped_frames + 1u;
  pthread_mutex_unlock(&state.mutex);
  assert(h2_gizclaw_player_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_player_get_status(service, &local) == H2_PAL_OK);
  assert(!strcmp(local.state, "stopped") && local.error_code[0] == '\0' &&
         local.error_message[0] == '\0');
  status = device_player_status(service);
  assert(!strcmp(status.state, "stopped") && !status.has_error_code &&
         !status.has_error_message && status.error_code[0] == '\0' &&
         status.error_message[0] == '\0');
  wait_player_error_frame(&state, &state.stopped_frames, expected_stopped);

  /* audioplayer.stop RPC after "error" clears error details in reply and
   * telemetry. */
  pthread_mutex_lock(&state.mutex);
  expected_error = state.error_frames + 1u;
  pthread_mutex_unlock(&state.mutex);
  assert(h2_gizclaw_player_play(service, device_span(url)) == H2_PAL_OK);
  wait_player_error_frame(&state, &state.error_frames, expected_error);
  pthread_mutex_lock(&state.mutex);
  expected_stopped = state.stopped_frames + 1u;
  pthread_mutex_unlock(&state.mutex);
  h2_gizclaw_rpc_provider_response_t response;
  gizclaw_rpc_v1_ClientDeviceAudioPlayerStopRequest stop = {0};
  assert(device_call(service, H2_GIZCLAW_TOOL_AUDIOPLAYER_STOP,
                     gizclaw_rpc_v1_ClientDeviceAudioPlayerStopRequest_fields,
                     &stop, &response) == 0);
  gizclaw_rpc_v1_ClientDeviceAudioPlayerGetResponse reply = {0};
  pb_istream_t input =
      pb_istream_from_buffer(response.payload.data, response.payload.len);
  assert(pb_decode(&input,
                   gizclaw_rpc_v1_ClientDeviceAudioPlayerGetResponse_fields,
                   &reply));
  assert(reply.has_value && !strcmp(reply.value.state, "stopped") &&
         !reply.value.has_error_code && !reply.value.has_error_message &&
         reply.value.error_code[0] == '\0' &&
         reply.value.error_message[0] == '\0');
  wait_player_error_frame(&state, &state.stopped_frames, expected_stopped);

  /* audioplayer.play RPC directly from "error" transitions to "buffering"
   * without stale error details, and canceling it on RPC failure clears back
   * to "stopped" without error details. */
  pthread_mutex_lock(&state.mutex);
  expected_error = state.error_frames + 1u;
  pthread_mutex_unlock(&state.mutex);
  assert(h2_gizclaw_player_play(service, device_span(url)) == H2_PAL_OK);
  wait_player_error_frame(&state, &state.error_frames, expected_error);
  pthread_mutex_lock(&state.mutex);
  state.block_http = true;
  expected_buffering = state.buffering_frames + 1u;
  expected_error = state.error_frames + 1u;
  pthread_mutex_unlock(&state.mutex);
  gizclaw_rpc_v1_ClientDeviceAudioPlayerPlayRequest play = {0};
  assert(device_call(service, H2_GIZCLAW_TOOL_AUDIOPLAYER_PLAY,
                     gizclaw_rpc_v1_ClientDeviceAudioPlayerPlayRequest_fields,
                     &play, &response) == 0);
  reply = (gizclaw_rpc_v1_ClientDeviceAudioPlayerGetResponse){0};
  input = pb_istream_from_buffer(response.payload.data, response.payload.len);
  assert(pb_decode(&input,
                   gizclaw_rpc_v1_ClientDeviceAudioPlayerGetResponse_fields,
                   &reply));
  assert(reply.has_value && !strcmp(reply.value.state, "buffering") &&
         !reply.value.has_error_code && !reply.value.has_error_message &&
         reply.value.error_code[0] == '\0' &&
         reply.value.error_message[0] == '\0');
  assert(response.on_complete);
  response.on_complete(response.complete_user, H2_PAL_OK);
  wait_player_error_frame(&state, &state.buffering_frames, expected_buffering);
  pthread_mutex_lock(&state.mutex);
  state.block_http = false;
  pthread_mutex_unlock(&state.mutex);
  wait_player_error_frame(&state, &state.error_frames, expected_error);
  pthread_mutex_lock(&state.mutex);
  expected_stopped = state.stopped_frames + 1u;
  pthread_mutex_unlock(&state.mutex);
  assert(device_call(service, H2_GIZCLAW_TOOL_AUDIOPLAYER_PLAY,
                     gizclaw_rpc_v1_ClientDeviceAudioPlayerPlayRequest_fields,
                     &play, &response) == 0);
  assert(response.on_complete);
  response.on_complete(response.complete_user, H2_PAL_ERR_CLOSED);
  status = device_player_status(service);
  assert(!strcmp(status.state, "stopped") && !status.has_error_code &&
         !status.has_error_message && status.error_code[0] == '\0' &&
         status.error_message[0] == '\0');
  wait_player_error_frame(&state, &state.stopped_frames, expected_stopped);

  pthread_mutex_lock(&state.mutex);
  assert(!state.invalid_non_error);
  pthread_mutex_unlock(&state.mutex);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  pthread_mutex_destroy(&state.mutex);
  h2_gizclaw_test_set_telemetry_send(NULL, NULL);
}

static void test_device_ota_telemetry_copy(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  char id[] = "attempt", error[512];
  memset(error, 'x', sizeof(error));
  h2_gizclaw_telemetry_observation_t observations[2] = {
      {
          .kind = H2_GIZCLAW_TELEMETRY_OTA,
          .value.ota = {.state = H2_GIZCLAW_OTA_STATE_FAILED,
                        .update_id = {id, 7},
                        .has_error_message = true,
                        .error_message = {error, 512}},
      },
      {.kind = H2_GIZCLAW_TELEMETRY_SYSTEM}};
  h2_gizclaw_telemetry_frame_t frame = {
      .sequence = 19, .observations = observations, .observation_count = 2};
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_telemetry_send(
             service, 0, &frame, 1000, &request) == H2_PAL_ERR_INVALID_ARG);
  frame.observation_count = 1;
  assert(h2_gizclaw_req_create_telemetry_send(service, 0, &frame, 1000,
                                              &request) == H2_PAL_OK);
  id[0] = 'z';
  memset(error, 'y', sizeof(error));
  h2_gizclaw_test_set_ota_send(ota_telemetry_capture, NULL);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 2000) == H2_PAL_ERR_WOULD_BLOCK);
  h2_gizclaw_req_release(request);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_test_set_ota_send(NULL, NULL);
}

static void test_req_telemetry_copy_and_backpressure(void) {
  static const h2_pal_time_vtable_t vtable = {
      .get_monotonic_ms = fake_req_clock,
      .get_wall_ms = fake_valid_wall,
      .get_wall_status = fake_valid_wall_status};
  for (unsigned mode = 0u; mode < 5u; ++mode) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    const h2_pal_time_api_t time = {.user = &env, .vtable = &vtable};
    service->client_config.time = &time;
    env.rpc_result = mode == 0u   ? H2_PAL_OK
                     : mode == 1u ? H2_PAL_ERR_WOULD_BLOCK
                     : mode == 2u ? H2_PAL_ERR_IO
                                  : H2_PAL_ERR_CLOSED;
    h2_gizclaw_test_set_telemetry_send(fake_req_telemetry_send, &env);
    char rat[] = "wifi";
    h2_gizclaw_telemetry_observation_t observation = {
        .kind = H2_GIZCLAW_TELEMETRY_NETWORK,
        .value.network = {.has_rat = true, .rat = {rat, 4u}},
    };
    const h2_gizclaw_telemetry_frame_t frame = {
        .sequence = 7u,
        .observations = &observation,
        .observation_count = 1u,
    };
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_telemetry_send(service, 1u, &frame, 30u,
                                                &request) == H2_PAL_OK);
    rat[0] = 'X';
    if (mode == 4u) {
      /* Releasing a CREATED request never submits a packet. */
      h2_gizclaw_req_release(request);
      assert(h2_atomic_load(&env.rpc_start_count) == 0u);
      assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
      assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
      h2_gizclaw_test_set_telemetry_send(NULL, NULL);
      continue;
    }
    if (mode == 3u) h2_atomic_store(&env.connect_gate, false);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    if (mode == 3u) {
      assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
      h2_atomic_store(&env.connect_gate, true);
    }
    assert(h2_gizclaw_req_wait(request, 2000u) == env.rpc_result);
    assert(h2_gizclaw_req_wait(request, 0u) == env.rpc_result);
    assert(h2_gizclaw_resp_parse_telemetry_send(request) == env.rpc_result);
    assert(h2_atomic_load(&env.rpc_start_count) == (mode == 3u ? 0u : 1u));
    assert(h2_atomic_load(&env.completion_count) == 0u);
    h2_gizclaw_req_release(request);
    rat[0] = 'w';
    if (mode != 3u) {
      assert(h2_gizclaw_rpc_telemetry_send(service, &frame, 30u) ==
             env.rpc_result);
      assert(h2_atomic_load(&env.rpc_start_count) == 2u);
    }
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    h2_gizclaw_test_set_telemetry_send(NULL, NULL);
  }
}

/* Cellular identity fixtures. They must reach the wire byte for byte and never
 * reach h2_pal_log or an operation trace. */
#define TELEMETRY_IMEI "353490069873319"
#define TELEMETRY_IMSI "460001234567"

typedef struct telemetry_identity_capture {
  unsigned calls;
  bool borrowed_copy;
  bool encoded;
  bool identity_absent;
} telemetry_identity_capture_t;

static void* telemetry_platform_malloc(void* user, size_t size) {
  (void)user;
  return malloc(size);
}
static void* telemetry_platform_realloc(void* user, void* ptr, size_t size) {
  (void)user;
  return realloc(ptr, size);
}
static void telemetry_platform_free(void* user, void* ptr) {
  (void)user;
  free(ptr);
}
static int64_t telemetry_platform_time(void* user) {
  (void)user;
  return 0;
}
static int telemetry_platform_random(void* user, uint8_t* out, size_t len) {
  (void)user;
  memset(out, 0, len);
  return GZC_OK;
}
static void telemetry_platform_log(void* user, gzc_log_level_t level,
                                   gzc_str_t message) {
  (void)user;
  (void)level;
  (void)message;
}
static const gzc_platform_t telemetry_platform = {
    NULL,
    telemetry_platform_malloc,
    telemetry_platform_realloc,
    telemetry_platform_free,
    telemetry_platform_time,
    telemetry_platform_time,
    telemetry_platform_random,
    telemetry_platform_log,
};

static bool telemetry_bytes_contain(const uint8_t* data, size_t len,
                                    const uint8_t* needle, size_t needle_len) {
  if (needle_len > len) return false;
  for (size_t offset = 0u; offset + needle_len <= len; ++offset) {
    if (memcmp(data + offset, needle, needle_len) == 0) return true;
  }
  return false;
}

/* NetworkObservation carries imei on tag 6 and imsi on tag 7, both LEN. */
static bool telemetry_encodes_identity(const gzc_telemetry_frame_t* frame,
                                       bool expected) {
  uint8_t imei_field[2u + sizeof(TELEMETRY_IMEI) - 1u] = {
      0x32u, (uint8_t)(sizeof(TELEMETRY_IMEI) - 1u)};
  uint8_t imsi_field[2u + sizeof(TELEMETRY_IMSI) - 1u] = {
      0x3au, (uint8_t)(sizeof(TELEMETRY_IMSI) - 1u)};
  memcpy(imei_field + 2, TELEMETRY_IMEI, sizeof(TELEMETRY_IMEI) - 1u);
  memcpy(imsi_field + 2, TELEMETRY_IMSI, sizeof(TELEMETRY_IMSI) - 1u);
  gzc_buf_t payload;
  gzc_buf_init(&payload);
  const bool ok = gzc_telemetry_encode_frame(frame, &telemetry_platform,
                                             &payload) == GZC_OK;
  const bool found = ok &&
                     telemetry_bytes_contain(payload.data, payload.len,
                                             imei_field, sizeof(imei_field)) &&
                     telemetry_bytes_contain(payload.data, payload.len,
                                             imsi_field, sizeof(imsi_field));
  gzc_buf_free(&payload, &telemetry_platform);
  return ok && found == expected;
}

static int telemetry_identity_send(void* user,
                                   const gzc_telemetry_frame_t* frame) {
  telemetry_identity_capture_t* capture = user;
  ++capture->calls;
  const gzc_telemetry_network_t* network = &frame->observations[0].network;
  if (capture->identity_absent) {
    capture->borrowed_copy = !network->has_imei && !network->has_imsi;
    capture->encoded = telemetry_encodes_identity(frame, false);
    return GZC_OK;
  }
  capture->borrowed_copy =
      frame->observation_count == 1u &&
      frame->observations[0].kind == GZC_TELEMETRY_OBSERVATION_NETWORK &&
      network->has_imei && network->imei.len == sizeof(TELEMETRY_IMEI) - 1u &&
      memcmp(network->imei.data, TELEMETRY_IMEI, sizeof(TELEMETRY_IMEI) - 1u) ==
          0 &&
      network->has_imsi && network->imsi.len == sizeof(TELEMETRY_IMSI) - 1u &&
      memcmp(network->imsi.data, TELEMETRY_IMSI, sizeof(TELEMETRY_IMSI) - 1u) ==
          0;
  capture->encoded = telemetry_encodes_identity(frame, true);
  return GZC_OK;
}

typedef struct telemetry_log_capture {
  unsigned calls;
  bool leaked;
} telemetry_log_capture_t;
static int telemetry_capture_log(void* user, h2_pal_log_level_t level,
                                 const char* scope, const char* message) {
  telemetry_log_capture_t* capture = user;
  (void)level;
  (void)scope;
  ++capture->calls;
  if (strstr(message, TELEMETRY_IMEI) || strstr(message, TELEMETRY_IMSI))
    capture->leaked = true;
  return H2_PAL_OK;
}

static void telemetry_identity_reject(
    h2_gizclaw_service_t* service,
    const h2_gizclaw_telemetry_network_t* network) {
  const h2_gizclaw_telemetry_observation_t observation = {
      .kind = H2_GIZCLAW_TELEMETRY_NETWORK, .value.network = *network};
  const h2_gizclaw_telemetry_frame_t frame = {
      .sequence = 7u, .observations = &observation, .observation_count = 1u};
  h2_gizclaw_req_t* request = (h2_gizclaw_req_t*)1;
  assert(h2_gizclaw_req_create_telemetry_send(
             service, 1u, &frame, 30u, &request) == H2_PAL_ERR_INVALID_ARG);
  assert(request == NULL);
}

static void test_req_telemetry_network_identity(void) {
  static const h2_pal_time_vtable_t vtable = {
      .get_monotonic_ms = fake_req_clock,
      .get_wall_ms = fake_valid_wall,
      .get_wall_status = fake_valid_wall_status};
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  const h2_pal_time_api_t time = {.user = &env, .vtable = &vtable};
  telemetry_log_capture_t log_capture = {0};
  static const h2_pal_log_vtable_t log_vtable = {.write =
                                                     telemetry_capture_log};
  const h2_pal_log_api_t log = {.user = &log_capture, .vtable = &log_vtable};
  service->client_config.time = &time;
  service->client_config.log = &log;
  env.rpc_result = H2_PAL_OK;
  telemetry_identity_capture_t capture = {0};
  h2_gizclaw_test_set_telemetry_send(telemetry_identity_send, &capture);

  char rat[] = "lte";
  char imei[] = TELEMETRY_IMEI;
  char imsi[] = TELEMETRY_IMSI;
  h2_gizclaw_telemetry_observation_t observation = {
      .kind = H2_GIZCLAW_TELEMETRY_NETWORK,
      .value.network = {.has_rat = true,
                        .rat = {rat, 3u},
                        .has_imei = true,
                        .imei = {imei, sizeof(imei) - 1u},
                        .has_imsi = true,
                        .imsi = {imsi, sizeof(imsi) - 1u}},
  };
  const h2_gizclaw_telemetry_frame_t frame = {
      .sequence = 7u, .observations = &observation, .observation_count = 1u};
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_telemetry_send(service, 1u, &frame, 30u,
                                              &request) == H2_PAL_OK);
  /* The request owns its copy, so mutating the borrowed spans changes nothing.
   */
  imei[0] = 'X';
  imsi[0] = 'X';
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
  assert(h2_gizclaw_resp_parse_telemetry_send(request) == H2_PAL_OK);
  h2_gizclaw_req_release(request);
  assert(capture.calls == 1u && capture.borrowed_copy && capture.encoded);
  imei[0] = TELEMETRY_IMEI[0];
  imsi[0] = TELEMETRY_IMSI[0];

  /* An empty span is the same as an unset field: nothing is encoded. */
  capture = (telemetry_identity_capture_t){.identity_absent = true};
  observation.value.network.imei = (h2_gizclaw_str_t){0};
  observation.value.network.imsi = (h2_gizclaw_str_t){0};
  assert(h2_gizclaw_rpc_telemetry_send(service, &frame, 30u) == H2_PAL_OK);
  assert(capture.calls == 1u && capture.borrowed_copy && capture.encoded);

  h2_gizclaw_telemetry_network_t network = {
      .has_rat = true,
      .rat = {rat, 3u},
      .has_imei = true,
      .imei = {imei, sizeof(imei) - 1u},
  };
  /* 14 digits, 16 digits and a non-digit are all rejected before the wire.
   * The overlength spans are all-digit buffers, so only the length check can
   * reject them. */
  char imei_long[] = TELEMETRY_IMEI "0";
  char imsi_long[] = TELEMETRY_IMSI "0000";
  network.imei.len = sizeof(imei) - 2u;
  telemetry_identity_reject(service, &network);
  network.imei = (h2_gizclaw_str_t){imei_long, sizeof(imei_long) - 1u};
  telemetry_identity_reject(service, &network);
  network.imei = (h2_gizclaw_str_t){imei, sizeof(imei) - 1u};
  imei[7] = 'A';
  telemetry_identity_reject(service, &network);
  imei[7] = TELEMETRY_IMEI[7];
  /* imsi accepts 6 to 15 digits and rejects anything shorter or longer. */
  network.has_imei = false;
  network.has_imsi = true;
  network.imsi = (h2_gizclaw_str_t){imsi, 5u};
  telemetry_identity_reject(service, &network);
  network.imsi = (h2_gizclaw_str_t){imsi_long, sizeof(imsi_long) - 1u};
  telemetry_identity_reject(service, &network);
  /* The 6 and 15 digit ends of the imsi range are both accepted. */
  capture = (telemetry_identity_capture_t){.identity_absent = true};
  {
    const h2_gizclaw_telemetry_observation_t bounds[2] = {
        {.kind = H2_GIZCLAW_TELEMETRY_NETWORK,
         .value.network = {.has_rat = true,
                           .rat = {rat, 3u},
                           .has_imsi = true,
                           .imsi = {imsi_long, 6u}}},
        {.kind = H2_GIZCLAW_TELEMETRY_NETWORK,
         .value.network = {.has_rat = true,
                           .rat = {rat, 3u},
                           .has_imsi = true,
                           .imsi = {imsi_long, 15u}}},
    };
    for (size_t i = 0u; i < 2u; ++i) {
      const h2_gizclaw_telemetry_frame_t bound_frame = {
          .sequence = 7u, .observations = &bounds[i], .observation_count = 1u};
      assert(h2_gizclaw_rpc_telemetry_send(service, &bound_frame, 30u) ==
             H2_PAL_OK);
    }
    assert(capture.calls == 2u);
  }
  network.imsi = (h2_gizclaw_str_t){imsi, 6u};
  imsi[3] = '-';
  telemetry_identity_reject(service, &network);
  imsi[3] = TELEMETRY_IMSI[3];
  /* Wi-Fi has no subscriber identity, whatever the case of the RAT token. */
  network.has_imei = true;
  network.imei = (h2_gizclaw_str_t){imei, sizeof(imei) - 1u};
  network.imsi = (h2_gizclaw_str_t){imsi, sizeof(imsi) - 1u};
  char wifi[] = "WiFi";
  network.rat = (h2_gizclaw_str_t){wifi, 4u};
  telemetry_identity_reject(service, &network);
  network.has_imei = false;
  telemetry_identity_reject(service, &network);
  network.has_imsi = false;
  network.has_connected = true;
  {
    /* Without an identity the same Wi-Fi observation still encodes. */
    const h2_gizclaw_telemetry_observation_t wifi_observation = {
        .kind = H2_GIZCLAW_TELEMETRY_NETWORK, .value.network = network};
    const h2_gizclaw_telemetry_frame_t wifi_frame = {
        .sequence = 7u,
        .observations = &wifi_observation,
        .observation_count = 1u};
    capture = (telemetry_identity_capture_t){.identity_absent = true};
    assert(h2_gizclaw_rpc_telemetry_send(service, &wifi_frame, 30u) ==
           H2_PAL_OK);
    assert(capture.calls == 1u && capture.borrowed_copy && capture.encoded);
  }

  assert(log_capture.calls > 0u && !log_capture.leaked);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_test_set_telemetry_send(NULL, NULL);
}

typedef struct kv_capture {
  unsigned calls;
  int result;
} kv_capture_t;

static int capture_kv(void* user, const gzc_telemetry_kv_frame_t* frame) {
  kv_capture_t* capture = user;
  ++capture->calls;
  assert(frame->sequence == 17u &&
         frame->observed_at_unix_ms == INT64_C(1800000000000));
  assert(frame->entry_count == 6u);
  static const char* values[] = {"null", "false", "0", "{\"a\":[1,true]}",
                                 "[]"};
  for (size_t i = 0u; i < frame->entry_count; ++i) {
    assert(frame->entries[i].key.len == 5u);
    assert(!memcmp(frame->entries[i].key.data, "state", 5u));
    if (i < 5u) {
      assert(!frame->entries[i].delete_key &&
             frame->entries[i].json_value.len == strlen(values[i]));
      assert(!memcmp(frame->entries[i].json_value.data, values[i],
                     strlen(values[i])));
    } else {
      assert(frame->entries[i].delete_key &&
             frame->entries[i].json_value.len == 0u);
      assert(frame->entries[i].observed_at_delta_ms == -7);
    }
  }
  gzc_buf_t payload;
  gzc_buf_init(&payload);
  assert(gzc_telemetry_encode_kv_frame(frame, &telemetry_platform, &payload) ==
         GZC_OK);
  pb_istream_t input = pb_istream_from_buffer(payload.data, payload.len);
  unsigned observations = 0u;
  while (input.bytes_left) {
    pb_wire_type_t wire;
    uint32_t tag;
    bool eof;
    assert(pb_decode_tag(&input, &wire, &tag, &eof));
    if (tag != 3u) {
      assert(pb_skip_field(&input, wire));
      continue;
    }
    pb_istream_t observation;
    assert(wire == PB_WT_STRING &&
           pb_make_string_substream(&input, &observation));
    bool kv_seen = false;
    while (observation.bytes_left) {
      assert(pb_decode_tag(&observation, &wire, &tag, &eof));
      if (tag == 17u) kv_seen = true;
      assert(pb_skip_field(&observation, wire));
    }
    assert(kv_seen && pb_close_string_substream(&input, &observation));
    ++observations;
  }
  assert(observations == 6u);
  gzc_buf_free(&payload, &telemetry_platform);
  return capture->result;
}

static void test_req_telemetry_kv(void) {
  for (unsigned mode = 0u; mode < 4u; ++mode) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    kv_capture_t capture = {.result =
                                mode == 1u ? GZC_ERR_WOULD_BLOCK : GZC_OK};
    h2_gizclaw_test_set_telemetry_kv_send(capture_kv, &capture);
    char key[] = "state";
    char values[][20] = {"null", "false", "0", "{\"a\":[1,true]}", "[]"};
    h2_gizclaw_telemetry_kv_t entries[6] = {0};
    for (size_t i = 0; i < 6u; ++i) {
      entries[i].key = (h2_gizclaw_str_t){key, 5u};
      if (i < 5u)
        entries[i].json_value =
            (h2_gizclaw_str_t){values[i], strlen(values[i])};
      else
        entries[i].delete_key = true;
    }
    entries[5].observed_at_delta_ms = -7;
    const h2_gizclaw_telemetry_kv_frame_t frame = {
        .sequence = 17u,
        .observed_at_unix_ms = INT64_C(1800000000000),
        .entries = entries,
        .entry_count = 6u};
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_telemetry_kv_send(service, 23u, &frame, 1000u,
                                                   &request) == H2_PAL_OK);
    memset(values, 'x', sizeof(values));
    key[0] = 'x';
    memset(entries, 0, sizeof(entries));
    assert(capture.calls == 0u);
    if (mode == 3u) {
      h2_gizclaw_req_release(request);
    } else {
      assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
      if (mode == 2u) assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
      const int expected = mode == 1u ? H2_PAL_ERR_WOULD_BLOCK : H2_PAL_OK;
      if (mode != 2u) {
        assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
        assert(h2_gizclaw_req_wait(request, 2000u) == expected);
        assert(h2_gizclaw_req_wait(request, 0u) == expected);
        assert(h2_gizclaw_resp_parse_telemetry_kv_send(request) == expected);
        assert(h2_gizclaw_resp_parse_telemetry_send(request) != H2_PAL_OK);
      }
      h2_gizclaw_req_release(request);
    }
    assert(capture.calls == (mode < 2u ? 1u : 0u));
    if (mode == 0u) {
      const h2_gizclaw_telemetry_kv_t synchronous[] = {
          {.key = {"state", 5u}, .json_value = {"null", 4u}},
          {.key = {"state", 5u}, .json_value = {"false", 5u}},
          {.key = {"state", 5u}, .json_value = {"0", 1u}},
          {.key = {"state", 5u}, .json_value = {"{\"a\":[1,true]}", 14u}},
          {.key = {"state", 5u}, .json_value = {"[]", 2u}},
          {.observed_at_delta_ms = -7,
           .key = {"state", 5u},
           .delete_key = true}};
      h2_gizclaw_telemetry_kv_frame_t sync_frame = frame;
      sync_frame.entries = synchronous;
      assert(h2_gizclaw_rpc_telemetry_kv_send(service, &sync_frame, 1000u) ==
             H2_PAL_OK);
      assert(capture.calls == 2u);
    }
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    h2_gizclaw_test_set_telemetry_kv_send(NULL, NULL);
  }

  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_gizclaw_telemetry_kv_t entries[17] = {0};
  for (size_t i = 0; i < 17u; ++i) {
    entries[i].key = (h2_gizclaw_str_t){"key", 3u};
    entries[i].json_value = (h2_gizclaw_str_t){"null", 4u};
  }
  h2_gizclaw_telemetry_kv_frame_t frame = {
      .sequence = 1u, .entries = entries, .entry_count = 16u};
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_telemetry_kv_send(service, 0u, &frame, 1000u,
                                                 &request) == H2_PAL_OK);
  h2_gizclaw_req_release(request);
  frame.entry_count = 17u;
  assert(h2_gizclaw_req_create_telemetry_kv_send(
             service, 0u, &frame, 1000u, &request) == H2_PAL_ERR_INVALID_ARG &&
         request == NULL);
  frame.entry_count = 1u;
  static const char* bad_json[] = {"", "nul", "{", "false true", "NaN", "[1,]"};
  for (size_t i = 0; i < sizeof(bad_json) / sizeof(bad_json[0]); ++i) {
    entries[0].json_value =
        (h2_gizclaw_str_t){bad_json[i], strlen(bad_json[i])};
    assert(h2_gizclaw_req_create_telemetry_kv_send(service, 0u, &frame, 1000u,
                                                   &request) ==
               H2_PAL_ERR_INVALID_ARG &&
           request == NULL);
  }
  entries[0].json_value = (h2_gizclaw_str_t){"null", 4u};
  entries[0].delete_key = true;
  assert(h2_gizclaw_req_create_telemetry_kv_send(
             service, 0u, &frame, 1000u, &request) == H2_PAL_ERR_INVALID_ARG);
  entries[0].delete_key = false;
  char key[65];
  memset(key, 'a', sizeof(key));
  entries[0].key = (h2_gizclaw_str_t){key, 64u};
  assert(h2_gizclaw_req_create_telemetry_kv_send(service, 0u, &frame, 1000u,
                                                 &request) == H2_PAL_OK);
  h2_gizclaw_req_release(request);
  entries[0].key.len = 65u;
  assert(h2_gizclaw_req_create_telemetry_kv_send(
             service, 0u, &frame, 1000u, &request) == H2_PAL_ERR_INVALID_ARG);
  entries[0].key = (h2_gizclaw_str_t){"\xc0\x80", 2u};
  assert(h2_gizclaw_req_create_telemetry_kv_send(
             service, 0u, &frame, 1000u, &request) == H2_PAL_ERR_INVALID_ARG);
  char large[1025];
  memset(large, 'a', sizeof(large));
  large[0] = '"';
  large[1023] = '"';
  for (size_t i = 0; i < 4u; ++i) {
    entries[i].key = (h2_gizclaw_str_t){"k", 1u};
    entries[i].json_value = (h2_gizclaw_str_t){large, 1024u};
  }
  frame.entry_count = 3u;
  assert(h2_gizclaw_req_create_telemetry_kv_send(service, 0u, &frame, 1000u,
                                                 &request) == H2_PAL_OK);
  h2_gizclaw_req_release(request);
  frame.entry_count = 4u;
  assert(h2_gizclaw_req_create_telemetry_kv_send(
             service, 0u, &frame, 1000u, &request) == H2_PAL_ERR_INVALID_ARG);
  frame.entry_count = 1u;
  entries[0].json_value.len = 1025u;
  assert(h2_gizclaw_req_create_telemetry_kv_send(
             service, 0u, &frame, 1000u, &request) == H2_PAL_ERR_INVALID_ARG);
  assert(h2_atomic_load(&env.rpc_start_count) == 0u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_req_workflow_public_paths(void) {
  static const uint8_t get_params[] = {0x0a, 11,  's', 't', 'o', 'r', 'y',
                                       '.',  'a', 'e', 's', 'o', 'p'};
  static const uint8_t list_params[] = {0x0a, 1, 'q', 0x10, 1, 0x1a, 1, 'a'};
  uint8_t response[] = {0x0a, 16,  0x0a, 11,  's', 't',  'o', 'r',
                        'y',  '.', 'a',  'e', 's', 'o',  'p', 0x1a,
                        1,    'a', 0x12, 1,   'p', 0x1a, 1,   'r'};
  for (unsigned list = 0u; list < 2u; ++list) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    env.expected_method = list ? H2_GIZCLAW_RPC_SERVER_WORKFLOW_LIST
                               : H2_GIZCLAW_RPC_SERVER_WORKFLOW_GET;
    env.expected_payload = list ? list_params : get_params;
    env.expected_payload_len = list ? sizeof(list_params) : sizeof(get_params);
    response[0] = list ? 0x12 : 0x0a;
    response[18] = list ? 0x22 : 0x12;
    response[21] = list ? 0x2a : 0x1a;
    env.response_payload = response;
    env.response_payload_len = sizeof(response);
    uint8_t bytes[2048];
    h2_gizclaw_resp_storage_t storage = {.data = bytes,
                                         .capacity = sizeof(bytes)};
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_workflow_get(
               service, 1u, (h2_gizclaw_str_t){"story..esop", 11u}, 1234u,
               &request) == H2_PAL_ERR_INVALID_ARG);
    assert(request == NULL && h2_atomic_load(&env.rpc_start_count) == 0u);
    char name[] = "story.aesop";
    const h2_gizclaw_str_t tag = {"a", 1u};
    const h2_gizclaw_str_t cursor = {"q", 1u};
    assert((list ? h2_gizclaw_req_create_workflow_list(
                       service, 1u, (h2_gizclaw_str_t[]){tag}, 1u, cursor, 1u,
                       1234u, &request)
                 : h2_gizclaw_req_create_workflow_get(
                       service, 1u, (h2_gizclaw_str_t){name, 11u}, 1234u,
                       &request)) == H2_PAL_OK);
    name[0] = 'X';
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
    h2_gizclaw_workflow_get_result_t result;
    h2_gizclaw_workflow_page_t page;
    assert(h2_gizclaw_resp_parse_workflow_get(request, &storage, &result) ==
           (list ? H2_PAL_ERR_INVALID_ARG : H2_PAL_OK));
    assert(h2_gizclaw_resp_parse_workflow_list(request, &storage, &page) ==
           (list ? H2_PAL_OK : H2_PAL_ERR_INVALID_ARG));
    h2_gizclaw_req_release(request);
    if (list) {
      assert(page.count == 1u &&
             strcmp(page.items[0].name, "story.aesop") == 0);
      assert(strcmp(page.runtime_profile_name, "p") == 0 &&
             strcmp(page.runtime_profile_revision, "r") == 0);
      assert(h2_gizclaw_rpc_workflow_list(service, (h2_gizclaw_str_t[]){tag},
                                          1u, cursor, 1u, 1234u, &storage,
                                          &page) == H2_PAL_OK);
    } else {
      assert(strcmp(result.workflow.name, "story.aesop") == 0);
      assert(strcmp(result.runtime_profile_name, "p") == 0 &&
             strcmp(result.runtime_profile_revision, "r") == 0);
      assert(h2_gizclaw_rpc_workflow_get(
                 service, (h2_gizclaw_str_t){"story.aesop", 11u}, 1234u,
                 &storage, &result) == H2_PAL_OK);
    }
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    assert(strcmp(list ? page.items[0].name : result.workflow.name,
                  "story.aesop") == 0);
  }
}

static void test_workflow_tag_selectors(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  const uint8_t response[] = {0x22, 1, 'p', 0x2a, 1, 'r'};
  const uint8_t two_tags[] = {0x10, 1,    0x1a, 6,    '6',  '-',
                              '8',  0xe5, 0xb2, 0x81, 0x1a, 6,
                              0xe6, 0x95, 0x85, 0xe4, 0xba, 0x8b};
  const uint8_t no_tags[] = {0x10, 1};
  env.expected_method = H2_GIZCLAW_RPC_SERVER_WORKFLOW_LIST;
  env.response_payload = response;
  env.response_payload_len = sizeof(response);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_req_t* request = NULL;
  for (unsigned scenario = 0; scenario < 2; ++scenario) {
    char age[] = "6-8\xe5\xb2\x81", content[] = "\xe6\x95\x85\xe4\xba\x8b";
    h2_gizclaw_str_t tags[] = {{age, sizeof(age) - 1u},
                               {content, sizeof(content) - 1u}};
    env.expected_payload = scenario ? no_tags : two_tags;
    env.expected_payload_len = scenario ? sizeof(no_tags) : sizeof(two_tags);
    assert(h2_gizclaw_req_create_workflow_list(
               service, 1u, scenario ? NULL : tags, scenario ? 0u : 2u,
               (h2_gizclaw_str_t){0}, 1u, 1234u, &request) == H2_PAL_OK);
    memset(age, 'x', sizeof(age) - 1u);
    memset(content, 'y', sizeof(content) - 1u);
    tags[0].data = NULL;
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
    h2_gizclaw_req_release(request);
  }
  unsigned before = h2_atomic_load(&env.rpc_start_count);
  char boundary[129];
  memset(boundary, 'x', sizeof(boundary));
  const char invalid_utf8[] = {(char)0xc0, (char)0x80};
  const h2_gizclaw_str_t invalid[] = {{NULL, 1u},
                                      {"", 0u},
                                      {boundary, 129u},
                                      {"a\0b", 3u},
                                      {invalid_utf8, sizeof(invalid_utf8)}};
  for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
    request = (h2_gizclaw_req_t*)(uintptr_t)1;
    assert(h2_gizclaw_req_create_workflow_list(
               service, 1u, &invalid[i], 1u, (h2_gizclaw_str_t){0}, 1u, 1234u,
               &request) == H2_PAL_ERR_INVALID_ARG);
    assert(!request);
  }
  h2_gizclaw_str_t repeated[32];
  for (size_t i = 0; i < 32; ++i)
    repeated[i] = (h2_gizclaw_str_t){boundary, 128u};
  assert(h2_gizclaw_req_create_workflow_list(
             service, 1u, repeated, 33u, (h2_gizclaw_str_t){0}, 1u, 1234u,
             &request) == H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_req_create_workflow_list(
             service, 1u, NULL, 1u, (h2_gizclaw_str_t){0}, 1u, 1234u,
             &request) == H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_req_create_workflow_list(service, 1u, repeated, 32u,
                                             (h2_gizclaw_str_t){0}, 1u, 1234u,
                                             &request) == H2_PAL_OK);
  h2_gizclaw_req_release(request);
  assert(h2_atomic_load(&env.rpc_start_count) == before);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

typedef struct test_contact_text {
  const char* data;
  size_t len;
} test_contact_text_t;

typedef struct test_contact_rpc {
  h2_gizclaw_rpc_method_t expected_method;
  const uint8_t* expected_request;
  size_t expected_request_len;
  const uint8_t* response;
  size_t response_len;
  bool has_error;
  int error_code;
  const char* error_message;
  size_t error_message_len;
  const char* error_reason;
  h2_pal_result_t transport_result;
  bool request_matches;
  int calls;
} test_contact_rpc_t;

typedef struct test_rpc_sequence {
  test_contact_rpc_t* steps;
  size_t step_count;
  size_t next_step;
} test_rpc_sequence_t;

static bool test_encode_contact_text(pb_ostream_t* stream,
                                     const pb_field_t* field,
                                     void* const* arg) {
  const test_contact_text_t* text = *arg;
  return text != NULL && pb_encode_tag_for_field(stream, field) &&
         pb_encode_string(stream, (const pb_byte_t*)text->data, text->len);
}

static bool test_encode_workspace_delete_response(uint8_t* buffer,
                                                  size_t capacity,
                                                  size_t* out_len) {
  gizclaw_rpc_v1_WorkspaceDeleteResponse response =
      gizclaw_rpc_v1_WorkspaceDeleteResponse_init_zero;
  test_contact_text_t text[] = {
      {.data = "workspace-1", .len = 11u},
      {.data = "chat", .len = 4u},
  };
  response.has_value = true;
  response.value.name.funcs.encode = test_encode_contact_text;
  response.value.name.arg = &text[0];
  response.value.workflow_name.funcs.encode = test_encode_contact_text;
  response.value.workflow_name.arg = &text[1];
  response.value.available = true;
  pb_ostream_t stream = pb_ostream_from_buffer(buffer, capacity);
  if (!pb_encode(&stream, gizclaw_rpc_v1_WorkspaceDeleteResponse_fields,
                 &response)) {
    return false;
  }
  *out_len = stream.bytes_written;
  return true;
}

static bool test_encode_workspace_parameters_set_response(uint8_t* buffer,
                                                          size_t capacity,
                                                          size_t* out_len) {
  gizclaw_rpc_v1_WorkspaceParametersSetResponse response =
      gizclaw_rpc_v1_WorkspaceParametersSetResponse_init_zero;
  test_contact_text_t text[] = {
      {.data = "workspace-1", .len = 11u},
      {.data = "chat", .len = 4u},
  };
  response.has_value = true;
  response.value.name.funcs.encode = test_encode_contact_text;
  response.value.name.arg = &text[0];
  response.value.workflow_name.funcs.encode = test_encode_contact_text;
  response.value.workflow_name.arg = &text[1];
  response.value.available = true;
  pb_ostream_t stream = pb_ostream_from_buffer(buffer, capacity);
  if (!pb_encode(&stream, gizclaw_rpc_v1_WorkspaceParametersSetResponse_fields,
                 &response)) {
    return false;
  }
  *out_len = stream.bytes_written;
  return true;
}

static test_rpc_sequence_t* workspace_test_sequence;
static test_contact_rpc_t* workspace_test_single;
static test_contact_rpc_t* workspace_test_current;
static void workspace_test_use_single(test_contact_rpc_t* mock) {
  workspace_test_sequence = NULL;
  workspace_test_single = mock;
}
static void workspace_test_use_sequence(test_rpc_sequence_t* sequence) {
  workspace_test_sequence = sequence;
  workspace_test_single = NULL;
}
static int workspace_test_start(h2_gizclaw_client_t* client,
                                h2_gizclaw_rpc_method_t method,
                                h2_gizclaw_rpc_bytes_t payload,
                                uint32_t timeout_ms,
                                h2_gizclaw_rpc_request_t** out_request) {
  assert(client == (h2_gizclaw_client_t*)s_env && timeout_ms <= 1234u &&
         timeout_ms > 0u);
  test_contact_rpc_t* mock = workspace_test_single;
  if (workspace_test_sequence != NULL) {
    assert(workspace_test_sequence->next_step <
           workspace_test_sequence->step_count);
    mock =
        &workspace_test_sequence->steps[workspace_test_sequence->next_step++];
  }
  assert(mock != NULL);
  ++mock->calls;
  mock->request_matches =
      method == mock->expected_method &&
      payload.len == mock->expected_request_len &&
      (payload.len == 0u ||
       memcmp(payload.data, mock->expected_request, payload.len) == 0);
  workspace_test_current = mock;
  *out_request = (h2_gizclaw_rpc_request_t*)mock;
  return H2_PAL_OK;
}
static int workspace_test_result(h2_gizclaw_rpc_request_t* request,
                                 h2_gizclaw_rpc_response_t* out_response) {
  test_contact_rpc_t* mock = (test_contact_rpc_t*)request;
  assert(mock == workspace_test_current);
  memset(out_response, 0, sizeof(*out_response));
  out_response->has_error = mock->has_error;
  out_response->error_code = mock->error_code;
  if (mock->transport_result != H2_PAL_OK) return mock->transport_result;
  if (mock->error_message_len != 0u) {
    out_response->error_message = h2_pal_mem_alloc(
        s_env->service->client_config.allocator, mock->error_message_len);
    assert(out_response->error_message != NULL);
    memcpy(out_response->error_message, mock->error_message,
           mock->error_message_len);
    out_response->error_message_len = mock->error_message_len;
  }
  if (mock->error_reason != NULL) {
    out_response->error_reason_len = strlen(mock->error_reason);
    out_response->error_reason =
        h2_pal_mem_alloc(s_env->service->client_config.allocator,
                         out_response->error_reason_len);
    assert(out_response->error_reason != NULL);
    memcpy(out_response->error_reason, mock->error_reason,
           out_response->error_reason_len);
  }
  if (mock->response_len != 0u) {
    out_response->result_payload = h2_pal_mem_alloc(
        s_env->service->client_config.allocator, mock->response_len);
    assert(out_response->result_payload != NULL);
    memcpy(out_response->result_payload, mock->response, mock->response_len);
    out_response->result_payload_len = mock->response_len;
  }
  return H2_PAL_OK;
}
static void workspace_test_destroy(h2_gizclaw_rpc_request_t* request) {
  (void)request;
}
static const h2_gizclaw_async_rpc_ops_t workspace_test_ops = {
    .start = workspace_test_start,
    .result = workspace_test_result,
    .cancel = workspace_test_destroy,
    .destroy = workspace_test_destroy,
};

typedef struct remote_error_hook {
  h2_gizclaw_req_t* request;
  h2_pal_result_t result;
  int error_code;
  const char* error_message;
  size_t error_message_len;
  bool has_error;
  unsigned calls;
} remote_error_hook_t;

typedef struct remote_log_capture {
  unsigned calls;
  h2_pal_log_level_t level;
  char message[256];
} remote_log_capture_t;

static int capture_remote_log(void* user, h2_pal_log_level_t level,
                              const char* scope, const char* message) {
  remote_log_capture_t* capture = user;
  if (strcmp(scope, "gizclaw") == 0 &&
      strstr(message, "stage=remote_") != NULL) {
    ++capture->calls;
    capture->level = level;
    (void)snprintf(capture->message, sizeof(capture->message), "%s", message);
  }
  return H2_PAL_OK;
}

static void test_workspace_pending_error_mapping(void) {
  static const struct {
    int code;
    const char* reason;
    h2_pal_result_t transport, expected;
  } cases[] = {
      {9, "WORKSPACE_PENDING_DELETION", H2_PAL_OK,
       H2_GIZCLAW_WORKSPACE_ERR_PENDING_DELETION},
      {9, "", H2_PAL_OK, H2_GIZCLAW_ERR_REMOTE},
      {9, "WORKSPACE_PENDING_DELETION-extra", H2_PAL_OK, H2_GIZCLAW_ERR_REMOTE},
      {9, "PERMISSION_LOOKUP_FAILED", H2_PAL_OK, H2_GIZCLAW_ERR_REMOTE},
      {7, "WORKSPACE_PENDING_DELETION", H2_PAL_OK, H2_GIZCLAW_ERR_REMOTE},
      {5, "WORKSPACE_PENDING_DELETION", H2_PAL_OK, H2_PAL_ERR_NOT_FOUND},
      {9, "WORKSPACE_PENDING_DELETION", H2_PAL_ERR_IO, H2_PAL_ERR_IO},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    test_contact_rpc_t mock = {.has_error = true,
                               .error_code = cases[i].code,
                               .error_reason = cases[i].reason,
                               .transport_result = cases[i].transport};
    workspace_test_use_single(&mock);
    h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_workspace_get(service, 1,
                                               (h2_gizclaw_str_t){"ws", 2},
                                               1000, &request) == H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000) == cases[i].expected);
    uint8_t bytes[1024];
    h2_gizclaw_resp_storage_t storage = {bytes, sizeof(bytes), 0};
    h2_gizclaw_workspace_get_result_t result;
    assert(h2_gizclaw_resp_parse_workspace_get(request, &storage, &result) ==
           cases[i].expected);
    h2_gizclaw_req_release(request);
    assert(h2_gizclaw_rpc_workspace_get(service, (h2_gizclaw_str_t){"ws", 2},
                                        1000, &storage,
                                        &result) == cases[i].expected);
    h2_gizclaw_workspace_t created;
    assert(h2_gizclaw_rpc_workspace_create(
               service, (h2_gizclaw_str_t){"chat", 4},
               (h2_gizclaw_str_t){"ws", 2}, 1000, &storage,
               &created) == cases[i].expected);
    h2_gizclaw_workspace_activation_t activation;
    assert(h2_gizclaw_rpc_workspace_reload_with_options(
               service, (h2_gizclaw_str_t){"ws", 2}, NULL, 1000, &storage,
               &activation) == cases[i].expected);
    /* The same reason cannot change an unrelated generic RPC's result. */
    h2_gizclaw_profile_t profile;
    const h2_pal_result_t generic =
        cases[i].transport != H2_PAL_OK ? cases[i].transport
        : cases[i].code == 5            ? H2_PAL_ERR_NOT_FOUND
                                        : H2_GIZCLAW_ERR_REMOTE;
    assert(h2_gizclaw_rpc_profile_get(service, 1000, &profile) == generic);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    h2_gizclaw_async_rpc_test_set_ops(NULL);
  }
}

static void test_req_remote_error_mapping(void) {
  static const struct {
    bool has_error;
    int code;
    h2_pal_result_t transport;
    h2_pal_result_t expected;
  } cases[] = {
      {true, H2_GIZCLAW_RPC_ERROR_NOT_FOUND, H2_PAL_OK, H2_PAL_ERR_NOT_FOUND},
      {true, H2_GIZCLAW_RPC_ERROR_UNIMPLEMENTED, H2_PAL_OK,
       H2_GIZCLAW_ERR_REMOTE},
      {true, H2_GIZCLAW_RPC_ERROR_INVALID_ARGUMENT, H2_PAL_OK,
       H2_GIZCLAW_ERR_REMOTE},
      {true, H2_GIZCLAW_RPC_ERROR_PERMISSION_DENIED, H2_PAL_OK,
       H2_GIZCLAW_ERR_REMOTE},
      {true, H2_GIZCLAW_RPC_ERROR_FAILED_PRECONDITION, H2_PAL_OK,
       H2_GIZCLAW_ERR_REMOTE},
      {true, H2_GIZCLAW_RPC_ERROR_RESOURCE_EXHAUSTED, H2_PAL_OK,
       H2_GIZCLAW_ERR_REMOTE},
      {true, H2_GIZCLAW_RPC_ERROR_UNAVAILABLE, H2_PAL_OK,
       H2_GIZCLAW_ERR_REMOTE},
      /* The retired HTTP number is no longer resource absence. */
      {true, 404, H2_PAL_OK, H2_GIZCLAW_ERR_REMOTE},
      {true, 0, H2_PAL_OK, H2_GIZCLAW_ERR_REMOTE},
      {true, INT_MIN, H2_PAL_OK, H2_GIZCLAW_ERR_REMOTE},
      {true, INT_MAX, H2_PAL_OK, H2_GIZCLAW_ERR_REMOTE},
      {true, H2_GIZCLAW_RPC_ERROR_NOT_FOUND, H2_PAL_ERR_TIMEOUT,
       H2_PAL_ERR_TIMEOUT},
      {true, H2_GIZCLAW_RPC_ERROR_NOT_FOUND, H2_PAL_ERR_FORMAT,
       H2_PAL_ERR_FORMAT},
      {true, H2_GIZCLAW_RPC_ERROR_NOT_FOUND, H2_PAL_ERR_IO, H2_PAL_ERR_IO},
      {false, H2_GIZCLAW_RPC_ERROR_NOT_FOUND, H2_PAL_OK, H2_PAL_OK},
  };
  /* A valid empty DeviceInfo, not an error response. */
  static const uint8_t payload[] = {0x0a, 0x00};
  static const char remote_message[] = "remote detail";
  for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    remote_log_capture_t capture = {0};
    static const h2_pal_log_vtable_t log_vtable = {.write = capture_remote_log};
    const h2_pal_log_api_t log = {.user = &capture, .vtable = &log_vtable};
    service->client_config.log = &log;
    test_contact_rpc_t mock = {
        .expected_method = H2_GIZCLAW_RPC_SERVER_INFO_GET,
        .has_error = cases[i].has_error,
        .error_code = cases[i].code,
        .error_message = cases[i].has_error && cases[i].transport == H2_PAL_OK
                             ? remote_message
                             : NULL,
        .error_message_len =
            cases[i].has_error && cases[i].transport == H2_PAL_OK
                ? sizeof(remote_message) - 1u
                : 0u,
        .transport_result = cases[i].transport,
        .response = payload,
        .response_len = sizeof(payload),
    };
    workspace_test_use_single(&mock);
    h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_profile_get(service, 1u, 1234u, &request) ==
           H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == cases[i].expected);
    assert(h2_gizclaw_req_wait(request, 0u) == cases[i].expected);
    h2_gizclaw_profile_t profile;
    memset(&profile, 0xa5, sizeof(profile));
    assert(h2_gizclaw_resp_parse_profile_get(request, &profile) ==
           cases[i].expected);
    assert(!profile.has_name && profile.name[0] == '\0');
    h2_gizclaw_req_release(request);
    memset(&profile, 0xa5, sizeof(profile));
    assert(h2_gizclaw_rpc_profile_get(service, 1234u, &profile) ==
           cases[i].expected);
    assert(!profile.has_name && profile.name[0] == '\0');
    assert(mock.request_matches && mock.calls == 2);
    if (cases[i].has_error && cases[i].transport == H2_PAL_OK) {
      assert(capture.calls == 2u);
      bool absent = cases[i].expected == H2_PAL_ERR_NOT_FOUND;
      assert(capture.level == (absent ? H2_PAL_LOG_INFO : H2_PAL_LOG_ERROR));
      char expected[128];
      (void)snprintf(expected, sizeof(expected), "method=%d rc=%d detail=%d ",
                     (int)H2_GIZCLAW_RPC_SERVER_INFO_GET,
                     (int)cases[i].expected, cases[i].code);
      assert(strstr(capture.message, expected) != NULL);
      assert(strstr(capture.message, absent ? "stage=remote_result "
                                            : "stage=remote_error ") != NULL);
      assert(strstr(capture.message, remote_message) == NULL);
    } else {
      assert(capture.calls == 0u);
    }
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    h2_gizclaw_async_rpc_test_set_ops(NULL);
  }
}

static int workspace_expect(int condition, const char* message) {
  if (!condition) fprintf(stderr, "FAIL workspace: %s\n", message);
  return !condition;
}
static void test_workspace_direct_input_update(void) {
  int fails = 0;
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  static const h2_pal_time_vtable_t time_vtable = {
      .get_monotonic_ms = fake_req_clock,
      .get_wall_ms = fake_valid_wall,
      .get_wall_status = fake_valid_wall_status};
  const h2_pal_time_api_t time = {.user = &env, .vtable = &time_vtable};
  service->client_config.time = &time;
  h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  uint8_t buffer[4096];
  h2_gizclaw_resp_storage_t storage = {.data = buffer,
                                       .capacity = sizeof(buffer)};
  const uint8_t workspace_get_request[] = {
      0x0a, 0x0b, 'w', 'o', 'r', 'k', 's', 'p', 'a', 'c', 'e', '-', '1',
  };
  const uint8_t workspace_parameters_set_request[] = {
      0x0a, 0x0b, 'w', 'o', 'r',  'k',  's',  'p',  'a',
      'c',  'e',  '-', '1', 0x12, 0x02, 0x08, 0x02,
  };
  uint8_t workspace_parameters_set_response[128];
  size_t workspace_parameters_set_response_len = 0u;
  fails += workspace_expect(test_encode_workspace_parameters_set_response(
                                workspace_parameters_set_response,
                                sizeof(workspace_parameters_set_response),
                                &workspace_parameters_set_response_len),
                            "workspace input put response fixture encodes");
  test_contact_rpc_t workspace_input_mock = {
      .expected_method = H2_GIZCLAW_RPC_SERVER_WORKSPACE_PARAMETERS_SET,
      .expected_request = workspace_parameters_set_request,
      .expected_request_len = sizeof(workspace_parameters_set_request),
      .response = workspace_parameters_set_response,
      .response_len = workspace_parameters_set_response_len,
  };
  workspace_test_use_single(&workspace_input_mock);
  h2_gizclaw_workspace_t workspace = {0};
  fails += workspace_expect(
      h2_gizclaw_rpc_workspace_set_parameters(
          service, (h2_gizclaw_str_t){.data = "workspace-1", .len = 11u},
          &(h2_gizclaw_workspace_parameters_patch_t){
              .has_input = true, .input = H2_GIZCLAW_WORKSPACE_INPUT_REALTIME},
          1234u, &storage, &workspace) == H2_PAL_OK,
      "workspace input update uses the direct parameters SET RPC");
  fails += workspace_expect(
      workspace_input_mock.calls == 1 && workspace_input_mock.request_matches &&
          strcmp(workspace.name, "workspace-1") == 0 &&
          strcmp(workspace.workflow_name, "chat") == 0 && workspace.available,
      "workspace input update is one request and owns its response");
  /* Verify every patch field combination on the wire and copied ownership,
   * including rate-only and fence-only patches. */
  for (unsigned mask = 1u; mask < 32u; ++mask) {
    h2_gizclaw_workspace_parameters_patch_t patch = {
        .has_input = (mask & 1u) != 0u,
        .input = H2_GIZCLAW_WORKSPACE_INPUT_PUSH_TO_TALK,
        .has_initiative = (mask & 2u) != 0u,
        .initiative = H2_GIZCLAW_CONVERSATION_INITIATIVE_AGENT,
        .has_agent_initiative_policy = (mask & 4u) != 0u,
        .agent_initiative_policy = H2_GIZCLAW_AGENT_INITIATIVE_ON_RELOAD,
        .has_tts_speech_rate_percent = (mask & 8u) != 0u,
        .tts_speech_rate_percent = 70,
        .has_safety_fence_level = (mask & 16u) != 0u,
        .safety_fence_level = "general"};
    uint8_t wire[64];
    memcpy(wire, workspace_get_request, sizeof(workspace_get_request));
    size_t n = sizeof(workspace_get_request);
    wire[n++] = 0x12;
    size_t patch_length = n++;
    if (patch.has_input) {
      wire[n++] = 0x08;
      wire[n++] = 1u;
    }
    if (patch.has_initiative || patch.has_agent_initiative_policy) {
      wire[n++] = 0x12;
      wire[n++] = (uint8_t)(2u * (patch.has_initiative +
                                  patch.has_agent_initiative_policy));
      if (patch.has_agent_initiative_policy) {
        wire[n++] = 0x08;
        wire[n++] = 2u;
      }
      if (patch.has_initiative) {
        wire[n++] = 0x10;
        wire[n++] = 2u;
      }
    }
    if (patch.has_tts_speech_rate_percent) {
      wire[n++] = 0x18;
      wire[n++] = 70u;
    }
    if (patch.has_safety_fence_level) {
      wire[n++] = 0x2a;
      wire[n++] = 7u;
      memcpy(&wire[n], "general", 7u);
      n += 7u;
    }
    wire[patch_length] = (uint8_t)(n - patch_length - 1u);
    workspace_input_mock.expected_request = wire;
    workspace_input_mock.expected_request_len = n;
    workspace_input_mock.calls = 0;
    workspace_test_use_single(&workspace_input_mock);
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_workspace_set_parameters(
               service, mask, (h2_gizclaw_str_t){"workspace-1", 11u}, &patch,
               1234u, &request) == H2_PAL_OK);
    memset(&patch, 0, sizeof(patch));
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
    storage.used = 0u;
    assert(h2_gizclaw_resp_parse_workspace_set_parameters(
               request, &storage, &workspace) == H2_PAL_OK);
    assert(workspace_input_mock.calls == 1 &&
           workspace_input_mock.request_matches);
    h2_gizclaw_req_release(request);
  }
  const h2_gizclaw_workspace_parameters_patch_t invalid[] = {
      {0},
      {.has_input = true, .input = 0},
      {.has_initiative = true, .initiative = 0},
      {.has_agent_initiative_policy = true, .agent_initiative_policy = 0},
      /* The server answers INVALID_ARGUMENT outside 50..200, so reject the
       * boundaries and zero before any network I/O. */
      {.has_tts_speech_rate_percent = true, .tts_speech_rate_percent = 49},
      {.has_tts_speech_rate_percent = true, .tts_speech_rate_percent = 201},
      {.has_tts_speech_rate_percent = true, .tts_speech_rate_percent = 0},
      {.has_tts_speech_rate_percent = true, .tts_speech_rate_percent = -1}};
  for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_workspace_set_parameters(
               service, 0u, (h2_gizclaw_str_t){"workspace-1", 11u}, &invalid[i],
               1234u, &request) == H2_PAL_ERR_INVALID_ARG);
    assert(request == NULL);
  }
  storage.used = 0u;

  const uint8_t* workspace_request = workspace_get_request;
  uint8_t workspace_response[128];
  size_t workspace_response_len = 0u;
  fails += workspace_expect(test_encode_workspace_delete_response(
                                workspace_response, sizeof(workspace_response),
                                &workspace_response_len),
                            "workspace delete response fixture encodes");
  test_contact_rpc_t mock = {
      .expected_method = H2_GIZCLAW_RPC_SERVER_WORKSPACE_DELETE,
      .expected_request = workspace_request,
      .expected_request_len = sizeof(workspace_get_request),
      .response = workspace_response,
      .response_len = workspace_response_len,
  };
  workspace_test_use_single(&mock);
  fails += workspace_expect(
      h2_gizclaw_rpc_workspace_delete(
          service, (h2_gizclaw_str_t){.data = "workspace-1", .len = 11u}, 1234u,
          &storage, &workspace) == H2_PAL_OK,
      "workspace delete accepts the typed mocked RPC response");
  fails += workspace_expect(
      mock.calls == 1 && mock.request_matches &&
          strcmp(workspace.name, "workspace-1") == 0 &&
          strcmp(workspace.workflow_name, "chat") == 0 && workspace.available,
      "workspace delete encodes method 28 and owns its snapshot");
  storage.used = 0u;

  mock = (test_contact_rpc_t){
      .expected_method = H2_GIZCLAW_RPC_SERVER_WORKSPACE_DELETE,
      .expected_request = workspace_request,
      .expected_request_len = sizeof(workspace_get_request),
      .has_error = true,
      .error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND,
  };
  workspace.name = (char*)0x1;
  fails += workspace_expect(
      h2_gizclaw_rpc_workspace_delete(
          service, (h2_gizclaw_str_t){.data = "workspace-1", .len = 11u}, 1234u,
          &storage, &workspace) == H2_PAL_ERR_NOT_FOUND &&
          workspace.name == NULL,
      "workspace delete maps RPC errors and clears output");

  const char invalid_utf8[] = {(char)0xc0, (char)0x80};
  fails += workspace_expect(
      h2_gizclaw_rpc_workspace_delete(
          service, (h2_gizclaw_str_t){.data = invalid_utf8, .len = 2u}, 1234u,
          &storage, &workspace) == H2_PAL_ERR_INVALID_ARG &&
          workspace.name == NULL,
      "workspace delete rejects invalid UTF-8 before RPC dispatch");

  assert(fails == 0);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_unavailable_workspace_without_a_workflow_alias(void) {
  for (unsigned list = 0u; list < 2u; ++list) {
    for (unsigned available = 0u; available < 2u; ++available) {
      test_env_t env;
      h2_gizclaw_service_t* service = create_profile_service(&env);
      env.expected_method = list ? H2_GIZCLAW_RPC_SERVER_WORKSPACE_LIST
                                 : H2_GIZCLAW_RPC_SERVER_WORKSPACE_GET;
      static const uint8_t get_params[] = {0x0a, 2u, 'w', 's'};
      static const uint8_t list_params[] = {0x10, 1u};
      env.expected_payload = list ? list_params : get_params;
      env.expected_payload_len =
          list ? sizeof(list_params) : sizeof(get_params);
      /* An unavailable Workspace has no alias in the current Profile.
       * Proto3 omits its empty workflow_name and false available fields. */
      uint8_t response[] = {0x0a, 6u,   0x1a, 2u,  'w',  's', 0x58,
                            0u,   0x12, 1u,   'p', 0x1a, 1u,  'r'};
      response[0] = list ? 0x12 : 0x0a;
      response[7] = (uint8_t)available;
      response[8] = list ? 0x22 : 0x12;
      response[11] = list ? 0x2a : 0x1a;
      size_t response_len = sizeof(response);
      if (!available) {
        response[1] = 4u;
        memmove(response + 6u, response + 8u, 6u);
        response_len -= 2u;
      }
      env.response_payload = response;
      env.response_payload_len = response_len;
      assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
      uint8_t buffer[2048];
      h2_gizclaw_resp_storage_t storage = {buffer, sizeof(buffer), 0u};
      h2_gizclaw_workspace_page_t page = {0};
      h2_gizclaw_workspace_get_result_t get = {0};
      const h2_pal_result_t rc =
          list ? h2_gizclaw_rpc_workspace_list(service, (h2_gizclaw_str_t){0},
                                               1u, 1234u, &storage, &page)
               : h2_gizclaw_rpc_workspace_get(service,
                                              (h2_gizclaw_str_t){"ws", 2u},
                                              1234u, &storage, &get);
      assert(rc == (available ? H2_PAL_ERR_FORMAT : H2_PAL_OK));
      if (!available) {
        const h2_gizclaw_workspace_t* value =
            list ? &page.items[0] : &get.workspace;
        if (list) assert(page.count == 1u);
        assert(strcmp(value->name, "ws") == 0);
        assert(!value->available && value->workflow_name != NULL &&
               value->workflow_name[0] == '\0');
      }
      assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
      assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    }
  }
}

static void test_workspace_request_and_response_paths(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  static const h2_pal_time_vtable_t tv = {
      .get_monotonic_ms = fake_req_clock,
      .get_wall_ms = fake_valid_wall,
      .get_wall_status = fake_valid_wall_status};
  const h2_pal_time_api_t time = {.user = &env, .vtable = &tv};
  service->client_config.time = &time;
  h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  uint8_t buffer[8192];
  h2_gizclaw_resp_storage_t storage = {.data = buffer,
                                       .capacity = sizeof(buffer)};
  h2_gizclaw_req_t* request = NULL;
  char name[] = "ws", workflow[] = "story.aesop";
  const h2_gizclaw_str_t ws = {name, 2u}, flow = {workflow, 11u};
  static const uint8_t get_request[] = {0x0a, 2, 'w', 's'};
  static const uint8_t get_response[] = {0x0a, 10, 0x1a, 2,    'w', 's',
                                         0x32, 4,  'c',  'h',  'a', 't',
                                         0x12, 1,  'p',  0x1a, 1,   'r'};
  test_contact_rpc_t mock = {
      .expected_method = H2_GIZCLAW_RPC_SERVER_WORKSPACE_GET,
      .expected_request = get_request,
      .expected_request_len = sizeof(get_request),
      .response = get_response,
      .response_len = sizeof(get_response)};
  workspace_test_use_single(&mock);
  assert(h2_gizclaw_req_create_workspace_get(service, 1u, ws, 1234u,
                                             &request) == H2_PAL_OK);
  h2_gizclaw_workspace_get_result_t get;
  assert(h2_gizclaw_resp_parse_workspace_get(request, &storage, &get) ==
         H2_PAL_ERR_INVALID_STATE);
  name[0] = 'x';
  assert(mock.calls == 0);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
         mock.request_matches);
  h2_gizclaw_workspace_t value;
  assert(h2_gizclaw_resp_parse_workspace_delete(request, &storage, &value) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_resp_parse_workspace_get(request, &storage, &get) ==
         H2_PAL_OK);
  h2_gizclaw_req_release(request);
  name[0] = 'w';
  assert(strcmp(get.workspace.name, "ws") == 0 &&
         strcmp(get.runtime_profile_name, "p") == 0);
  assert(h2_gizclaw_rpc_workspace_get(service, ws, 1234u, &storage, &get) ==
         H2_PAL_OK);
  static const uint8_t create_request[] = {0x0a, 17,  0x0a, 2,   'w', 's', 0x1a,
                                           11,   's', 't',  'o', 'r', 'y', '.',
                                           'a',  'e', 's',  'o', 'p'};
  static const uint8_t value_response[] = {0x0a, 10, 0x1a, 2,   'w', 's',
                                           0x32, 4,  'c',  'h', 'a', 't'};
  mock = (test_contact_rpc_t){
      .expected_method = H2_GIZCLAW_RPC_SERVER_WORKSPACE_CREATE,
      .expected_request = create_request,
      .expected_request_len = sizeof(create_request),
      .response = value_response,
      .response_len = sizeof(value_response)};
  workspace_test_use_single(&mock);
  assert(h2_gizclaw_req_create_workspace_create(service, 1u, flow, ws, 1234u,
                                                &request) == H2_PAL_OK);
  memset(workflow, 'x', 11u);
  assert(mock.calls == 0);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
         mock.request_matches);
  assert(h2_gizclaw_resp_parse_workspace_create(request, &storage, &value) ==
         H2_PAL_OK);
  assert(strcmp(value.workflow_name, "chat") == 0);
  h2_gizclaw_req_release(request);
  memcpy(workflow, "story.aesop", 11u);
  assert(h2_gizclaw_rpc_workspace_create(service, flow, ws, 1234u, &storage,
                                         &value) == H2_PAL_OK);
  assert(h2_gizclaw_req_create_workspace_create(
             service, 1u, (h2_gizclaw_str_t){"story..esop", 11u}, ws, 1234u,
             &request) == H2_PAL_ERR_INVALID_ARG &&
         request == NULL);

  static const uint8_t list_request[] = {0x10, 1};
  static const uint8_t list_response[] = {0x12, 10, 0x1a, 2,    'w', 's',
                                          0x32, 4,  'c',  'h',  'a', 't',
                                          0x22, 1,  'p',  0x2a, 1,   'r'};
  mock = (test_contact_rpc_t){
      .expected_method = H2_GIZCLAW_RPC_SERVER_WORKSPACE_LIST,
      .expected_request = list_request,
      .expected_request_len = sizeof(list_request),
      .response = list_response,
      .response_len = sizeof(list_response)};
  h2_gizclaw_workspace_page_t page;
  assert(h2_gizclaw_req_create_workspace_list(service, 1u,
                                              (h2_gizclaw_str_t){0}, 1u, 1234u,
                                              &request) == H2_PAL_OK);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
         mock.request_matches);
  h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
  assert(h2_gizclaw_resp_parse_workspace_list(request, &tiny, &page) ==
             H2_PAL_ERR_NO_SPACE &&
         tiny.used == 0u);
  assert(h2_gizclaw_resp_parse_workspace_list(request, &storage, &page) ==
         H2_PAL_OK);
  assert(page.count == 1u && strcmp(page.items[0].workflow_name, "chat") == 0);
  h2_gizclaw_req_release(request);
  assert(h2_gizclaw_rpc_workspace_list(service, (h2_gizclaw_str_t){0}, 1u,
                                       1234u, &storage, &page) == H2_PAL_OK);

  static const uint8_t history_request[] = {0x10, 1, 0x18, 1,
                                            0x22, 2, 'w',  's'};
  static const uint8_t history_response[] = {0x0a, 2, 0x08, 1};
  mock = (test_contact_rpc_t){
      .expected_method = H2_GIZCLAW_RPC_SERVER_WORKSPACE_HISTORY_LIST,
      .expected_request = history_request,
      .expected_request_len = sizeof(history_request),
      .response = history_response,
      .response_len = sizeof(history_response)};
  h2_gizclaw_workspace_history_page_t history;
  assert(h2_gizclaw_req_create_workspace_history_list(
             service, 1u, ws, (h2_gizclaw_str_t){0}, 1u,
             H2_GIZCLAW_WORKSPACE_HISTORY_ORDER_ASC, 1234u,
             &request) == H2_PAL_OK);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
         mock.request_matches);
  assert(h2_gizclaw_resp_parse_workspace_history_list(request, &storage,
                                                      &history) == H2_PAL_OK &&
         history.available);
  h2_gizclaw_req_release(request);
  assert(h2_gizclaw_rpc_workspace_history_list(
             service, ws, (h2_gizclaw_str_t){0}, 1u,
             H2_GIZCLAW_WORKSPACE_HISTORY_ORDER_ASC, 1234u, &storage,
             &history) == H2_PAL_OK);

  static const uint8_t activate_request[] = {0x0a, 4, 0x0a, 2, 'w', 's'};
  static const uint8_t activate_response[] = {0x0a, 10, 0x0a, 2, 'w', 's',
                                              0x40, 3,  0x6a, 2, 'w', 's'};
  test_contact_rpc_t steps[] = {
      {.expected_method = H2_GIZCLAW_RPC_SERVER_RUN_WORKSPACE_SET,
       .expected_request = activate_request,
       .expected_request_len = sizeof(activate_request),
       .response = activate_response,
       .response_len = sizeof(activate_response)},
      {.expected_method = H2_GIZCLAW_RPC_SERVER_RUN_WORKSPACE_RELOAD,
       .response = activate_response,
       .response_len = sizeof(activate_response)}};
  test_rpc_sequence_t sequence = {.steps = steps, .step_count = 2u};
  workspace_test_use_sequence(&sequence);
  h2_gizclaw_workspace_activation_t activation;
  assert(h2_gizclaw_req_create_workspace_activate(service, 1u, ws, 1234u,
                                                  &request) == H2_PAL_OK);
  assert(sequence.next_step == 0u);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
  assert(sequence.next_step == 1u && steps[0].request_matches);
  assert(h2_gizclaw_resp_parse_workspace_activate(request, &storage,
                                                  &activation) == H2_PAL_OK);
  assert(activation.runtime_state == H2_GIZCLAW_WORKSPACE_RUNTIME_RUNNING);
  assert(h2_gizclaw_resp_parse_workspace_reload(
             request, &storage, &activation) == H2_PAL_ERR_INVALID_ARG);
  h2_gizclaw_req_release(request);
  assert(h2_gizclaw_req_create_workspace_reload(service, 2u, 1234u, &request) ==
         H2_PAL_OK);
  assert(sequence.next_step == 1u);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
  assert(sequence.next_step == 2u && steps[1].request_matches);
  assert(h2_gizclaw_resp_parse_workspace_activate(
             request, &storage, &activation) == H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_resp_parse_workspace_reload(request, &storage,
                                                &activation) == H2_PAL_OK);
  h2_gizclaw_req_release(request);
  sequence.next_step = 0u;
  assert(h2_gizclaw_rpc_workspace_activate(service, ws, 1234u, &storage,
                                           &activation) == H2_PAL_OK);
  assert(sequence.next_step == 1u);
  assert(h2_gizclaw_rpc_workspace_reload(service, 1234u, &storage,
                                         &activation) == H2_PAL_OK);
  assert(sequence.next_step == 2u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  assert(strcmp(get.workspace.name, "ws") == 0 &&
         strcmp(value.workflow_name, "chat") == 0 &&
         strcmp(page.items[0].name, "ws") == 0 &&
         strcmp(activation.workspace_name, "ws") == 0);
}

static void test_workspace_list_options(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  static const h2_pal_time_vtable_t tv = {
      .get_monotonic_ms = fake_req_clock,
      .get_wall_ms = fake_valid_wall,
      .get_wall_status = fake_valid_wall_status};
  const h2_pal_time_api_t time = {.user = &env, .vtable = &tv};
  service->client_config.time = &time;
  h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  uint8_t buffer[4096];
  h2_gizclaw_resp_storage_t storage = {.data = buffer,
                                       .capacity = sizeof(buffer)};
  h2_gizclaw_workspace_page_t page;
  h2_gizclaw_req_t* request = NULL;
  static const uint8_t empty_page[] = {0x22, 1, 'p', 0x2a, 1, 'r'};
  static const uint8_t unfiltered[] = {0x10, 1};
  test_contact_rpc_t mock = {
      .expected_method = H2_GIZCLAW_RPC_SERVER_WORKSPACE_LIST,
      .expected_request = unfiltered,
      .expected_request_len = sizeof(unfiltered),
      .response = empty_page,
      .response_len = sizeof(empty_page)};
  workspace_test_use_single(&mock);
  assert(h2_gizclaw_req_create_workspace_list_with_options(
             service, 1u, NULL, (h2_gizclaw_str_t){0}, 1u, 1234u, &request) ==
         H2_PAL_OK);
  assert(mock.calls == 0);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
         mock.request_matches);
  assert(h2_gizclaw_resp_parse_workspace_list(request, &storage, &page) ==
         H2_PAL_OK);
  assert(page.count == 0u && !page.has_next && page.next_cursor == NULL &&
         strcmp(page.runtime_profile_name, "p") == 0);
  h2_gizclaw_req_release(request);

  /* Inspect exact nanopb bytes: absent, explicit false, explicit true.
   * Mutating borrowed inputs after create must not change the request. */
  for (unsigned selector = 0u; selector < 3u; ++selector) {
    char prefix[] = "pre", cursor[] = "next";
    h2_gizclaw_workspace_list_options_t options = {.prefix = {prefix, 3u},
                                                   .has_system = selector != 0u,
                                                   .system = selector != 1u};
    const uint8_t expected[] = {0x0a, 4,    'n', 'e',  'x',
                                't',  0x10, 1,   0x1a, 3,
                                'p',  'r',  'e', 0x20, selector == 2u ? 1 : 0};
    /* An ordinary unavailable Workspace remains a valid result. */
    const uint8_t response[] = {
        0x08, 1,    0x12, 12,  0x1a, 2,   'w',  's',
        0x32, 4,    'c',  'h', 'a',  't', 0x40, selector == 2u ? 1 : 0,
        0x1a, 4,    'n',  'e', 'x',  't', 0x22, 1,
        'p',  0x2a, 1,    'r'};
    mock.expected_request = expected;
    mock.expected_request_len = sizeof(expected) - (selector == 0u ? 2u : 0u);
    mock.response = response;
    mock.response_len = sizeof(response);
    mock.calls = 0;
    assert(h2_gizclaw_req_create_workspace_list_with_options(
               service, 2u, &options, (h2_gizclaw_str_t){cursor, 4u}, 1u, 1234u,
               &request) == H2_PAL_OK);
    prefix[0] = cursor[0] = 'X';
    options.has_system = !options.has_system;
    options.system = !options.system;
    assert(mock.calls == 0);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches && mock.calls == 1);
    storage.used = 0u;
    assert(h2_gizclaw_resp_parse_workspace_list(request, &storage, &page) ==
           H2_PAL_OK);
    assert(page.count == 1u && page.has_next &&
           strcmp(page.next_cursor, "next") == 0 &&
           page.items[0].system == (selector == 2u) &&
           !page.items[0].available);
    h2_gizclaw_req_release(request);

    prefix[0] = 'p';
    cursor[0] = 'n';
    options.has_system = selector != 0u;
    options.system = selector != 1u;
    storage.used = 0u;
    assert(h2_gizclaw_rpc_workspace_list_with_options(
               service, &options, (h2_gizclaw_str_t){cursor, 4u}, 1u, 1234u,
               &storage, &page) == H2_PAL_OK);
    assert(mock.request_matches && mock.calls == 2 && page.count == 1u);
  }

  static const uint8_t ordinary[] = {0x10, 1, 0x20, 0};
  h2_gizclaw_workspace_list_options_t options = {.has_system = true};
  mock.expected_request = ordinary;
  mock.expected_request_len = sizeof(ordinary);
  mock.response = empty_page;
  mock.response_len = sizeof(empty_page);
  storage.used = 0u;
  assert(h2_gizclaw_rpc_workspace_list_with_options(
             service, &options, (h2_gizclaw_str_t){0}, 1u, 1234u, &storage,
             &page) == H2_PAL_OK);
  assert(mock.request_matches && page.count == 0u && !page.has_next);
  mock.has_error = true;
  mock.error_code = H2_GIZCLAW_RPC_ERROR_ABORTED;
  mock.response = NULL;
  mock.response_len = 0u;
  assert(h2_gizclaw_rpc_workspace_list_with_options(
             service, &options, (h2_gizclaw_str_t){0}, 1u, 1234u, &storage,
             &page) == H2_GIZCLAW_ERR_REMOTE);
  assert(mock.request_matches && page.count == 0u && !page.has_next);

  static const h2_gizclaw_str_t invalid_prefixes[] = {
      {NULL, 1u}, {"p\0x", 3u}, {"\xff", 1u}, {"p", 256u}};
  const int calls = mock.calls;
  for (size_t i = 0u;
       i < sizeof(invalid_prefixes) / sizeof(invalid_prefixes[0]); ++i) {
    options.prefix = invalid_prefixes[i];
    request = (h2_gizclaw_req_t*)service;
    assert(h2_gizclaw_req_create_workspace_list_with_options(
               service, 3u, &options, (h2_gizclaw_str_t){0}, 1u, 1234u,
               &request) == H2_PAL_ERR_INVALID_ARG);
    assert(request == NULL && mock.calls == calls);
  }
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_async_rpc_test_set_ops(NULL);
}

static void test_run_stop_downlink(void) {
  for (unsigned attached = 0u; attached < 2u; ++attached) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
    h2_gizclaw_track_t* track = NULL;
    const h2_gizclaw_pcm_track_config_t track_config = {
        .allocator = service->client_config.allocator,
        .uplink_capacity = 1024u,
        .downlink_capacity = 4096u};
    assert(h2_gizclaw_pcm_track_create(&track_config, &track) == H2_PAL_OK);
    assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
    h2_gizclaw_conversation_t* conversation = NULL;
    assert(h2_gizclaw_conversation_create(
               service, (h2_gizclaw_str_t){"room-b", 6u}, NULL, NULL, NULL,
               &conversation) == H2_PAL_OK);
    h2_gizclaw_session_t* session = NULL;
    if (attached) {
      static const h2_gizclaw_str_t tags[] = {{"test", 4u}};
      const h2_gizclaw_session_config_t config = {
          .service = service,
          .mem = service->client_config.allocator,
          .sync = service->config.sync,
          .time = service->client_config.time,
          .tags = tags,
          .tag_count = 1u,
          .max_workflows = 1u,
          .catalog_bytes = 4096u};
      assert(h2_gizclaw_session_create(&config, &session) == H2_PAL_OK);
    }
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    h2_gizclaw_resp_storage_t storage = {0};
    const uint8_t packet[] = {0xf8, 0xff, 0xfe};
    uint8_t pcm[640] = {1};
    assert(h2_gizclaw_service_media_write_opus(service, packet,
                                               sizeof(packet)) == H2_PAL_OK);
    assert(h2_gizclaw_service_pcm_write_internal(service, pcm, sizeof(pcm)) ==
           H2_PAL_OK);
    static const uint8_t stopped[] = {0x0a, 0x00};
    test_contact_rpc_t mock = {.expected_method = 20,
                               .response = stopped,
                               .response_len = sizeof(stopped)};
    workspace_test_use_single(&mock);
    assert(h2_gizclaw_rpc_run_stop(service, 1234u, &storage) == H2_PAL_OK);
    assert(mock.calls == 1 && mock.request_matches && storage.used == 0u);
    assert(h2_gizclaw_pcm_track_read(track, pcm, sizeof(pcm)) ==
           H2_PAL_ERR_WOULD_BLOCK);
    size_t writes = h2_gizclaw_conversation_downlink_writes_internal(service);
    h2_gizclaw_conversation_downlink_step_internal(service);
    assert(h2_gizclaw_conversation_downlink_writes_internal(service) == writes);
    for (unsigned failure = 0u; failure < 2u; ++failure) {
      mock = (test_contact_rpc_t){
          .expected_method = 20,
          .has_error = failure == 0u,
          .error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND,
          .transport_result = failure ? H2_PAL_ERR_TIMEOUT : H2_PAL_OK};
      h2_pal_result_t expected =
          failure ? H2_PAL_ERR_TIMEOUT : H2_PAL_ERR_NOT_FOUND;
      assert(h2_gizclaw_rpc_run_stop(service, 1234u, &storage) == expected);
      assert(mock.calls == 1 && mock.request_matches);
      if (session != NULL) {
        h2_gizclaw_session_state_t state;
        assert(h2_gizclaw_session_snapshot(session, &state) == H2_PAL_OK);
        assert(state.workspace == H2_GIZCLAW_SESSION_FAILED);
        assert(state.last_error == expected);
      }
    }
    if (session != NULL) {
      assert(h2_gizclaw_session_close(session) == H2_PAL_OK);
      mock.calls = 0;
      assert(h2_gizclaw_rpc_run_stop(service, 1234u, &storage) ==
             H2_PAL_ERR_CLOSED);
      assert(mock.calls == 0);
      assert(h2_gizclaw_session_destroy(&session) == H2_PAL_OK);
    }
    h2_gizclaw_conversation_release(conversation);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
    h2_gizclaw_async_rpc_test_set_ops(NULL);
  }
}

static void test_workspace_safety_fence(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  static const h2_pal_time_vtable_t tv = {
      .get_monotonic_ms = fake_req_clock,
      .get_wall_ms = fake_valid_wall,
      .get_wall_status = fake_valid_wall_status};
  const h2_pal_time_api_t time = {.user = &env, .vtable = &tv};
  service->client_config.time = &time;
  h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);

  uint8_t set_response[128];
  size_t set_response_len = 0u;
  assert(test_encode_workspace_parameters_set_response(
      set_response, sizeof(set_response), &set_response_len));
  static const uint8_t reload_response[] = {0x0a, 10, 0x0a, 2, 'w', 's',
                                            0x40, 3,  0x6a, 2, 'w', 's'};
  static const struct {
    bool present;
    const char* level;
  } cases[] = {
      {false, "Invalid"}, /* An absent invalid value must be ignored. */
      {true, "off"},      {true, "general"},
      {true, "child"},    {true, "strict_v2"},
  };
  const h2_gizclaw_str_t name = {"ws", 2u};
  uint8_t buffer[1024];
  h2_gizclaw_resp_storage_t storage = {buffer, sizeof(buffer), 0u};
  h2_gizclaw_workspace_t workspace;
  h2_gizclaw_workspace_activation_t activation;
  for (unsigned reload = 0u; reload < 2u; ++reload) {
    test_contact_rpc_t mock = {
        .expected_method =
            reload ? H2_GIZCLAW_RPC_SERVER_RUN_WORKSPACE_RELOAD_WITH_OPTIONS
                   : H2_GIZCLAW_RPC_SERVER_WORKSPACE_PARAMETERS_SET,
        .response = reload ? reload_response : set_response,
        .response_len = reload ? sizeof(reload_response) : set_response_len};
    workspace_test_use_single(&mock);
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
      h2_gizclaw_workspace_parameters_patch_t patch = {
          .has_input = !cases[i].present,
          .input = H2_GIZCLAW_WORKSPACE_INPUT_REALTIME,
          .has_safety_fence_level = cases[i].present};
      strcpy(patch.safety_fence_level, cases[i].level);
      /* Field 5 carries the Profile identifier as a string. */
      uint8_t payload[32] = {0x0a, 2, 'w', 's', 0x12};
      size_t payload_len = 5u;
      if (cases[i].present) {
        size_t length = strlen(cases[i].level);
        payload[payload_len++] = (uint8_t)(length + 2u);
        payload[payload_len++] = 0x2a;
        payload[payload_len++] = (uint8_t)length;
        memcpy(&payload[payload_len], cases[i].level, length);
        payload_len += length;
      } else {
        payload[payload_len++] = 2u;
        payload[payload_len++] = 0x08;
        payload[payload_len++] = 2u;
      }
      mock.expected_request = payload;
      mock.expected_request_len = payload_len;
      mock.calls = 0;
      h2_gizclaw_req_t* request = NULL;
      assert((reload ? h2_gizclaw_req_create_workspace_reload_with_options(
                           service, 1u, name, &patch, 1234u, &request)
                     : h2_gizclaw_req_create_workspace_set_parameters(
                           service, 1u, name, &patch, 1234u, &request)) ==
             H2_PAL_OK);
      memset(&patch, 0, sizeof(patch));
      assert(mock.calls == 0);
      assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
      assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
      assert(mock.calls == 1 && mock.request_matches);
      h2_gizclaw_req_release(request);

      patch.has_input = !cases[i].present;
      patch.input = H2_GIZCLAW_WORKSPACE_INPUT_REALTIME;
      patch.has_safety_fence_level = cases[i].present;
      strcpy(patch.safety_fence_level, cases[i].level);
      storage.used = 0u;
      assert((reload ? h2_gizclaw_rpc_workspace_reload_with_options(
                           service, name, &patch, 1234u, &storage, &activation)
                     : h2_gizclaw_rpc_workspace_set_parameters(
                           service, name, &patch, 1234u, &storage,
                           &workspace)) == H2_PAL_OK);
      assert(mock.calls == 2 && mock.request_matches);
    }

    const char* const invalid[] = {"", "UPPER", "bad.dot", "-bad"};
    for (size_t i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
      h2_gizclaw_workspace_parameters_patch_t patch = {
          .has_input = true,
          .input = H2_GIZCLAW_WORKSPACE_INPUT_REALTIME,
          .has_safety_fence_level = true};
      strcpy(patch.safety_fence_level, invalid[i]);
      mock.calls = 0;
      h2_gizclaw_req_t* request = NULL;
      assert((reload ? h2_gizclaw_req_create_workspace_reload_with_options(
                           service, 1u, name, &patch, 1234u, &request)
                     : h2_gizclaw_req_create_workspace_set_parameters(
                           service, 1u, name, &patch, 1234u, &request)) ==
             H2_PAL_ERR_INVALID_ARG);
      assert(request == NULL && mock.calls == 0);
      storage.used = 0u;
      assert((reload ? h2_gizclaw_rpc_workspace_reload_with_options(
                           service, name, &patch, 1234u, &storage, &activation)
                     : h2_gizclaw_rpc_workspace_set_parameters(
                           service, name, &patch, 1234u, &storage,
                           &workspace)) == H2_PAL_ERR_INVALID_ARG);
      assert(mock.calls == 0);
    }
  }
  for (unsigned reload = 0u; reload < 2u; ++reload) {
    test_contact_rpc_t mock = {0};
    workspace_test_use_single(&mock);
    const h2_gizclaw_workspace_parameters_patch_t patch = {
        .has_safety_fence_level = true, .safety_fence_level = "child"};
    for (unsigned cancel = 0u; cancel < 2u; ++cancel) {
      h2_gizclaw_req_t* request = NULL;
      assert((reload ? h2_gizclaw_req_create_workspace_reload_with_options(
                           service, 1u, name, &patch, 1234u, &request)
                     : h2_gizclaw_req_create_workspace_set_parameters(
                           service, 1u, name, &patch, 1234u, &request)) ==
             H2_PAL_OK);
      if (cancel) {
        assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
        assert(h2_gizclaw_req_wait(request, 0u) == H2_PAL_ERR_CLOSED);
        assert((reload
                    ? h2_gizclaw_resp_parse_workspace_reload_with_options(
                          request, &storage, &activation)
                    : h2_gizclaw_resp_parse_workspace_set_parameters(
                          request, &storage, &workspace)) == H2_PAL_ERR_CLOSED);
      }
      h2_gizclaw_req_release(request);
      assert(mock.calls == 0);
    }
  }
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_workspace_fence_server_readback(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  static const h2_pal_time_vtable_t tv = {
      .get_monotonic_ms = fake_req_clock,
      .get_wall_ms = fake_valid_wall,
      .get_wall_status = fake_valid_wall_status};
  const h2_pal_time_api_t time = {.user = &env, .vtable = &tv};
  service->client_config.time = &time;
  h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  static const uint8_t get_request[] = {0x0a, 2u, 'w', 's'};
  test_contact_text_t text[] = {{.data = "ws", .len = 2u},
                                {.data = "chat", .len = 4u},
                                {.data = "profile", .len = 7u},
                                {.data = "revision", .len = 8u}};
  for (unsigned scenario = 0u; scenario < 3u; ++scenario) {
    gizclaw_rpc_v1_WorkspaceGetResponse response =
        gizclaw_rpc_v1_WorkspaceGetResponse_init_zero;
    response.has_value = true;
    response.value.name = (pb_callback_t){
        .funcs.encode = test_encode_contact_text, .arg = &text[0]};
    response.value.workflow_name = (pb_callback_t){
        .funcs.encode = test_encode_contact_text, .arg = &text[1]};
    response.value.available = true;
    response.value.has_parameters = true;
    response.value.parameters.which_value =
        gizclaw_rpc_v1_WorkspaceParameters_eino_workspace_parameters_tag;
    response.value.parameters.value.eino_workspace_parameters
        .has_safety_fence_level = scenario != 1u;
    strcpy(response.value.parameters.value.eino_workspace_parameters
               .safety_fence_level,
           scenario == 2u ? "Invalid" : "safe");
    response.runtime_profile_name = (pb_callback_t){
        .funcs.encode = test_encode_contact_text, .arg = &text[2]};
    response.runtime_profile_revision = (pb_callback_t){
        .funcs.encode = test_encode_contact_text, .arg = &text[3]};
    uint8_t response_bytes[256];
    pb_ostream_t output =
        pb_ostream_from_buffer(response_bytes, sizeof(response_bytes));
    assert(pb_encode(&output, gizclaw_rpc_v1_WorkspaceGetResponse_fields,
                     &response));
    test_contact_rpc_t mock = {
        .expected_method = H2_GIZCLAW_RPC_SERVER_WORKSPACE_GET,
        .expected_request = get_request,
        .expected_request_len = sizeof(get_request),
        .response = response_bytes,
        .response_len = output.bytes_written};
    workspace_test_use_single(&mock);
    uint8_t storage_bytes[1024];
    h2_gizclaw_resp_storage_t storage = {storage_bytes, sizeof(storage_bytes),
                                         0u};
    h2_gizclaw_workspace_get_result_t result = {0};
    const h2_pal_result_t rc = h2_gizclaw_rpc_workspace_get(
        service, (h2_gizclaw_str_t){"ws", 2u}, 1234u, &storage, &result);
    assert(rc == (scenario == 2u ? H2_PAL_ERR_FORMAT : H2_PAL_OK));
    assert(mock.calls == 1u && mock.request_matches);
    if (rc == H2_PAL_OK) {
      assert(result.has_safety_fence_level == (scenario == 0u));
      assert(strcmp(result.safety_fence_level, scenario == 0u ? "safe" : "") ==
             0);
      assert(strcmp(result.runtime_profile_revision, "revision") == 0);
    }
  }
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_async_rpc_test_set_ops(NULL);
}

/* Only the asynchronous transport is substituted here. Production Session,
 * requests, nanopb codecs, response parsing and confirmation all execute. */
static struct {
  test_contact_rpc_t rpc;
  h2_gizclaw_service_t* client_service;
  h2_gizclaw_session_t* session;
  gizclaw_rpc_v1_WorkspaceParametersPatch patch;
  h2_gizclaw_session_state_t at_send;
  unsigned reloads, sets, started, destroyed;
  unsigned failure;
  uint8_t response[128];
} fence_flow;

static int fence_flow_start(h2_gizclaw_client_t* client,
                            h2_gizclaw_rpc_method_t method,
                            h2_gizclaw_rpc_bytes_t payload, uint32_t timeout,
                            h2_gizclaw_rpc_request_t** out) {
  const h2_gizclaw_client_t* expected_client =
      fence_flow.client_service != NULL ? fence_flow.client_service->client
                                        : (h2_gizclaw_client_t*)s_env;
  assert(client == expected_client && timeout > 0u);
  ++fence_flow.started;
  test_contact_rpc_t* rpc = &fence_flow.rpc;
  *rpc = (test_contact_rpc_t){0};
  static const uint8_t registration[] = {0x0a, 1, 'p'};
  static const uint8_t catalog[] = {0x12, 9,   0x0a, 4, 'c', 'h',
                                    'a',  't', 0x1a, 1, 'a', 0x22,
                                    1,    'p', 0x2a, 1, 'r'};
  static const uint8_t workspace[] = {
      0x0a, 15,  0x0a, 1,    '1', 0x1a, 2, 'w', 's',  0x32, 4,  'c',
      'h',  'a', 't',  0x58, 1,   0x12, 1, 'p', 0x1a, 1,    'r'};
  if (method == H2_GIZCLAW_RPC_SERVER_REGISTER) {
    rpc->response = registration;
    rpc->response_len = sizeof(registration);
  } else if (method == H2_GIZCLAW_RPC_SERVER_WORKFLOW_LIST) {
    rpc->response = catalog;
    rpc->response_len = sizeof(catalog);
  } else if (method == H2_GIZCLAW_RPC_SERVER_WORKSPACE_GET) {
    rpc->response = workspace;
    rpc->response_len = sizeof(workspace);
  } else {
    pb_istream_t stream = pb_istream_from_buffer(payload.data, payload.len);
    assert(h2_gizclaw_session_snapshot(fence_flow.session,
                                       &fence_flow.at_send) == H2_PAL_OK);
    if (method == H2_GIZCLAW_RPC_SERVER_WORKSPACE_PARAMETERS_SET) {
      gizclaw_rpc_v1_WorkspaceParametersSetRequest message =
          gizclaw_rpc_v1_WorkspaceParametersSetRequest_init_zero;
      assert(pb_decode(&stream,
                       gizclaw_rpc_v1_WorkspaceParametersSetRequest_fields,
                       &message));
      assert(strcmp(message.name, "ws") == 0 && message.has_parameters);
      fence_flow.patch = message.parameters;
      ++fence_flow.sets;
      const h2_gizclaw_session_selection_t blocked = {.workspace_name = "ws"};
      assert(h2_gizclaw_session_select(fence_flow.session, &blocked, 1000u) ==
             H2_PAL_ERR_BUSY);
      assert(test_encode_workspace_parameters_set_response(
          fence_flow.response, sizeof(fence_flow.response),
          &rpc->response_len));
      rpc->response = fence_flow.response;
      if (fence_flow.failure == 7u) {
        rpc->has_error = true;
        rpc->error_code = H2_GIZCLAW_RPC_ERROR_UNAVAILABLE;
        rpc->response_len = 0u;
      }
    } else if (method == H2_GIZCLAW_RPC_SERVER_RUN_WORKSPACE_SET) {
      static const uint8_t running[] = {0x0a, 10, 0x0a, 2, 'w', 's',
                                        0x40, 3,  0x6a, 2, 'w', 's'};
      rpc->response = running;
      rpc->response_len = sizeof(running);
    } else {
      assert(method == H2_GIZCLAW_RPC_SERVER_RUN_WORKSPACE_RELOAD_WITH_OPTIONS);
      gizclaw_rpc_v1_ServerReloadRunWorkspaceWithOptionsRequest message =
          gizclaw_rpc_v1_ServerReloadRunWorkspaceWithOptionsRequest_init_zero;
      assert(pb_decode(
          &stream,
          gizclaw_rpc_v1_ServerReloadRunWorkspaceWithOptionsRequest_fields,
          &message));
      assert(!message.has_workspace_name ||
             strcmp(message.workspace_name, "ws") == 0);
      fence_flow.patch = message.parameters;
      ++fence_flow.reloads;
      assert(fence_flow.at_send.workspace == H2_GIZCLAW_SESSION_PREPARING);
      static const uint8_t running[] = {0x0a, 10, 0x0a, 2, 'w', 's',
                                        0x40, 3,  0x6a, 2, 'w', 's'};
      memcpy(fence_flow.response, running, sizeof(running));
      rpc->response = fence_flow.response;
      rpc->response_len = sizeof(running);
      if (fence_flow.failure == 1u) {
        rpc->has_error = true;
        rpc->error_code = H2_GIZCLAW_RPC_ERROR_INVALID_ARGUMENT;
        rpc->response_len = 0u;
      } else if (fence_flow.failure == 2u) {
        fence_flow.response[5] = 'x'; /* wrong active Workspace */
      } else if (fence_flow.failure == 3u) {
        fence_flow.response[7] = 2; /* STARTING is not confirmation */
      } else if (fence_flow.failure == 4u) {
        rpc->response_len = 1u; /* truncated activation */
      } else if (fence_flow.failure == 5u) {
        rpc->transport_result = H2_PAL_ERR_TIMEOUT;
      } else if (fence_flow.failure == 6u) {
        assert(h2_gizclaw_session_close(fence_flow.session) == H2_PAL_OK);
      }
    }
  }
  workspace_test_current = rpc;
  *out = (h2_gizclaw_rpc_request_t*)rpc;
  return H2_PAL_OK;
}

static void fence_flow_destroy(h2_gizclaw_rpc_request_t* request) {
  assert(request == (h2_gizclaw_rpc_request_t*)&fence_flow.rpc);
  ++fence_flow.destroyed;
}

static void test_workspace_fence_session_flow(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  static const h2_pal_time_vtable_t tv = {
      .get_monotonic_ms = fake_req_clock,
      .get_wall_ms = fake_valid_wall,
      .get_wall_status = fake_valid_wall_status};
  const h2_pal_time_api_t time = {.user = &env, .vtable = &tv};
  service->client_config.time = &time;
  static const h2_gizclaw_async_rpc_ops_t ops = {
      .start = fence_flow_start,
      .result = workspace_test_result,
      .cancel = workspace_test_destroy,
      .destroy = fence_flow_destroy};
  h2_gizclaw_async_rpc_test_set_ops(&ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  memset(&fence_flow, 0, sizeof(fence_flow));
  static const h2_gizclaw_str_t tags[] = {{"a", 1u}};
  const h2_gizclaw_session_config_t config = {
      .service = service,
      .mem = service->client_config.allocator,
      .sync = service->config.sync,
      .time = &time,
      .tags = tags,
      .tag_count = 1u,
      .max_workflows = 1u,
      .catalog_bytes = 4096u};
  assert(h2_gizclaw_session_create(&config, &fence_flow.session) == H2_PAL_OK);
  assert(h2_gizclaw_session_register(fence_flow.session, "token", 1000u) ==
         H2_PAL_OK);
  h2_gizclaw_workspace_parameters_patch_t patch = {
      .has_input = true,
      .input = H2_GIZCLAW_WORKSPACE_INPUT_PUSH_TO_TALK,
      .has_safety_fence_level = true,
      .safety_fence_level = "off"};
  h2_gizclaw_session_selection_t selection = {
      .workflow_name = "chat", .workspace_name = "ws", .parameters = &patch};
  assert(h2_gizclaw_session_select(fence_flow.session, &selection, 1000u) ==
         H2_PAL_OK);
  h2_gizclaw_session_state_t state;
  assert(h2_gizclaw_session_snapshot(fence_flow.session, &state) == H2_PAL_OK);
  assert(state.parameters.has_safety_fence_level &&
         strcmp(state.parameters.safety_fence_level, "off") == 0);
  assert(!fence_flow.at_send.parameters.has_safety_fence_level);
  unsigned reloads = fence_flow.reloads;
  assert(h2_gizclaw_session_select(fence_flow.session, &selection, 1000u) ==
         H2_PAL_OK);
  assert(fence_flow.reloads == reloads);

  uint8_t bytes[2048];
  h2_gizclaw_resp_storage_t storage = {bytes, sizeof(bytes), 0u};
  h2_gizclaw_workspace_activation_t activation;
  /* Every nonempty combination reaches the real reload encoder and merges
   * only confirmed, present members into the attached Session. */
  for (unsigned mask = 1u; mask < 32u; ++mask) {
    h2_gizclaw_session_state_t before = state;
    patch = (h2_gizclaw_workspace_parameters_patch_t){
        .has_input = (mask & 1u) != 0u,
        .input = H2_GIZCLAW_WORKSPACE_INPUT_REALTIME,
        .has_initiative = (mask & 2u) != 0u,
        .initiative = H2_GIZCLAW_CONVERSATION_INITIATIVE_AGENT,
        .has_agent_initiative_policy = (mask & 4u) != 0u,
        .agent_initiative_policy = H2_GIZCLAW_AGENT_INITIATIVE_ON_RELOAD,
        .has_tts_speech_rate_percent = (mask & 8u) != 0u,
        .tts_speech_rate_percent = 70,
        .has_safety_fence_level = (mask & 16u) != 0u};
    strcpy(patch.safety_fence_level,
           (const char* const[]){"off", "general", "child"}[mask % 3u]);
    storage.used = 0u;
    assert(h2_gizclaw_rpc_workspace_reload_with_options(
               service, (h2_gizclaw_str_t){"ws", 2u}, &patch, 1000u, &storage,
               &activation) == H2_PAL_OK);
    assert(fence_flow.patch.has_input == patch.has_input);
    assert(fence_flow.patch.has_conversation ==
           (patch.has_initiative || patch.has_agent_initiative_policy));
    assert(fence_flow.patch.has_tts_speech_rate_percent ==
           patch.has_tts_speech_rate_percent);
    assert(fence_flow.patch.has_safety_fence_level ==
           patch.has_safety_fence_level);
    assert(!patch.has_safety_fence_level ||
           strcmp(fence_flow.patch.safety_fence_level,
                  patch.safety_fence_level) == 0);
    assert(memcmp(&fence_flow.at_send.parameters, &before.parameters,
                  sizeof(before.parameters)) == 0);
    assert(h2_gizclaw_session_snapshot(fence_flow.session, &state) ==
           H2_PAL_OK);
    assert(state.workspace == H2_GIZCLAW_SESSION_READY);
    assert(strcmp(state.parameters.safety_fence_level,
                  patch.has_safety_fence_level
                      ? patch.safety_fence_level
                      : before.parameters.safety_fence_level) == 0);
  }

  /* A storage-only update cannot appear as applied. A subsequent omitted
   * reload cannot preserve a stale confirmation of the previous run. */
  patch = (h2_gizclaw_workspace_parameters_patch_t){
      .has_safety_fence_level = true, .safety_fence_level = "child"};
  h2_gizclaw_workspace_t workspace;
  storage.used = 0u;
  assert(h2_gizclaw_rpc_workspace_set_parameters(
             service, (h2_gizclaw_str_t){"ws", 2u}, &patch, 1000u, &storage,
             &workspace) == H2_PAL_OK);
  assert(fence_flow.sets == 1u && fence_flow.patch.has_safety_fence_level);
  h2_gizclaw_session_state_t stored;
  assert(h2_gizclaw_session_snapshot(fence_flow.session, &stored) == H2_PAL_OK);
  assert(memcmp(&state.parameters, &stored.parameters,
                sizeof(state.parameters)) == 0);
  /* SET-only activation must not consume the pending storage change. */
  storage.used = 0u;
  assert(h2_gizclaw_rpc_workspace_activate(service,
                                           (h2_gizclaw_str_t){"ws", 2u}, 1000u,
                                           &storage, &activation) == H2_PAL_OK);
  assert(h2_gizclaw_session_snapshot(fence_flow.session, &stored) == H2_PAL_OK);
  assert(memcmp(&state.parameters, &stored.parameters,
                sizeof(state.parameters)) == 0);
  reloads = fence_flow.reloads;
  selection.parameters = NULL;
  assert(h2_gizclaw_session_select(fence_flow.session, &selection, 1000u) ==
         H2_PAL_OK);
  assert(fence_flow.reloads == reloads + 1u);
  assert(h2_gizclaw_session_snapshot(fence_flow.session, &state) == H2_PAL_OK);
  assert(!state.parameters.has_safety_fence_level);
  selection.parameters = &patch;
  assert(h2_gizclaw_session_select(fence_flow.session, &selection, 1000u) ==
         H2_PAL_OK);

  const h2_pal_result_t errors[] = {H2_GIZCLAW_ERR_REMOTE, H2_PAL_ERR_FORMAT,
                                    H2_PAL_ERR_INVALID_STATE, H2_PAL_ERR_FORMAT,
                                    H2_PAL_ERR_TIMEOUT};
  for (unsigned i = 0u; i < sizeof(errors) / sizeof(errors[0]); ++i) {
    fence_flow.failure = i + 1u;
    strcpy(patch.safety_fence_level, "general");
    storage.used = 0u;
    h2_pal_result_t failure_rc = h2_gizclaw_rpc_workspace_reload_with_options(
        service, (h2_gizclaw_str_t){"ws", 2u}, &patch, 1000u, &storage,
        &activation);
    if (failure_rc != errors[i])
      fprintf(stderr, "fence failure mode %u: got %d expected %d\n", i + 1u,
              failure_rc, errors[i]);
    assert(failure_rc == errors[i]);
    assert(h2_gizclaw_session_snapshot(fence_flow.session, &state) ==
           H2_PAL_OK);
    assert(state.workspace == H2_GIZCLAW_SESSION_FAILED &&
           state.parameters.has_safety_fence_level);
    assert(strcmp(state.parameters.safety_fence_level, "child") == 0);
    fence_flow.failure = 0u;
    /* The server may have persisted GENERAL before failure. Omission cannot
     * re-confirm CHILD even though the later reload itself succeeds. */
    storage.used = 0u;
    assert(h2_gizclaw_rpc_workspace_reload_with_options(
               service, (h2_gizclaw_str_t){0}, NULL, 1000u, &storage,
               &activation) == H2_PAL_OK);
    assert(h2_gizclaw_session_snapshot(fence_flow.session, &state) ==
           H2_PAL_OK);
    assert(!state.parameters.has_safety_fence_level);
    strcpy(patch.safety_fence_level, "child");
    assert(h2_gizclaw_session_select(fence_flow.session, &selection, 1000u) ==
           H2_PAL_OK);
  }
  /* A failed set releases the serialized slot and retains the prior applied
   * value, but an identical subsequent selection must reconcile storage. */
  fence_flow.failure = 7u;
  storage.used = 0u;
  assert(h2_gizclaw_rpc_workspace_set_parameters(
             service, (h2_gizclaw_str_t){"ws", 2u}, &patch, 1000u, &storage,
             &workspace) == H2_GIZCLAW_ERR_REMOTE);
  reloads = fence_flow.reloads;
  fence_flow.failure = 0u;
  assert(h2_gizclaw_session_select(fence_flow.session, &selection, 1000u) ==
         H2_PAL_OK);
  assert(fence_flow.reloads == reloads + 1u);
  fence_flow.failure = 6u;
  strcpy(patch.safety_fence_level, "off");
  storage.used = 0u;
  assert(h2_gizclaw_rpc_workspace_reload_with_options(
             service, (h2_gizclaw_str_t){"ws", 2u}, &patch, 1000u, &storage,
             &activation) == H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_session_snapshot(fence_flow.session, &state) == H2_PAL_OK);
  assert(strcmp(state.parameters.safety_fence_level, "child") == 0);
  const unsigned submitted = fence_flow.started;
  storage.used = 0u;
  assert(h2_gizclaw_rpc_workspace_set_parameters(
             service, (h2_gizclaw_str_t){"ws", 2u}, &patch, 1000u, &storage,
             &workspace) == H2_PAL_ERR_CLOSED);
  assert(fence_flow.started == submitted);
  assert(fence_flow.destroyed == fence_flow.started);
  assert(h2_gizclaw_session_destroy(&fence_flow.session) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_async_rpc_test_set_ops(NULL);
}
static void test_workspace_reload_with_options(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  static const h2_pal_time_vtable_t tv = {
      .get_monotonic_ms = fake_req_clock,
      .get_wall_ms = fake_valid_wall,
      .get_wall_status = fake_valid_wall_status};
  const h2_pal_time_api_t time = {.user = &env, .vtable = &tv};
  service->client_config.time = &time;
  h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  static const h2_gizclaw_str_t tags[] = {{"test", 4u}};
  h2_gizclaw_session_config_t config = {
      .service = service,
      .mem = service->client_config.allocator,
      .sync = service->config.sync,
      .time = &time,
      .tags = tags,
      .tag_count = 1u,
      .max_workflows = 1u,
      .catalog_bytes = 4096u,
  };
  h2_gizclaw_session_t* session = NULL;
  assert(h2_gizclaw_session_create(&config, &session) == H2_PAL_OK);

  uint8_t buffer[2048];
  h2_gizclaw_resp_storage_t storage = {buffer, sizeof(buffer), 0u};
  static const uint8_t response[] = {0x0a, 10, 0x0a, 2, 'w', 's',
                                     0x40, 3,  0x6a, 2, 'w', 's'};
  for (unsigned mode = 0; mode < 4; ++mode) {
    char name[] = "ws";
    h2_gizclaw_str_t selection =
        mode & 1u ? (h2_gizclaw_str_t){name, 2u} : (h2_gizclaw_str_t){0};
    h2_gizclaw_workspace_parameters_patch_t patch = {
        .has_input = true,
        .input = H2_GIZCLAW_WORKSPACE_INPUT_REALTIME,
        .has_initiative = true,
        .initiative = H2_GIZCLAW_CONVERSATION_INITIATIVE_AGENT,
        .has_agent_initiative_policy = true,
        .agent_initiative_policy = H2_GIZCLAW_AGENT_INITIATIVE_ON_RELOAD,
        .has_tts_speech_rate_percent = true,
        .tts_speech_rate_percent = 70};
    uint8_t payload[32];
    size_t len = 0;
    if (mode & 1u) {
      const uint8_t name_bytes[] = {0x0a, 2, 'w', 's'};
      memcpy(payload + len, name_bytes, sizeof(name_bytes));
      len += sizeof(name_bytes);
    }
    if (mode & 2u) {
      /* parameters { input=2, conversation { policy=2, initiative=2 },
       * tts_speech_rate_percent=70 }: the rate is tag 3 of the patch. */
      const uint8_t patch_bytes[] = {0x12, 10, 0x08, 2, 0x12, 4,
                                     0x08, 2,  0x10, 2, 0x18, 70};
      memcpy(payload + len, patch_bytes, sizeof(patch_bytes));
      len += sizeof(patch_bytes);
    }
    test_contact_rpc_t mock = {
        .expected_method =
            H2_GIZCLAW_RPC_SERVER_RUN_WORKSPACE_RELOAD_WITH_OPTIONS,
        .expected_request = payload,
        .expected_request_len = len,
        .response = response,
        .response_len = sizeof(response)};
    workspace_test_use_single(&mock);
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_workspace_reload_with_options(
               service, 42u, selection, mode & 2u ? &patch : NULL, 1234u,
               &request) == H2_PAL_OK);
    name[0] = 'x';
    patch.input = H2_GIZCLAW_WORKSPACE_INPUT_PUSH_TO_TALK;
    h2_gizclaw_workspace_activation_t result;
    assert(h2_gizclaw_resp_parse_workspace_reload_with_options(
               request, &storage, &result) == H2_PAL_ERR_INVALID_STATE);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
    assert(mock.request_matches);
    assert(h2_gizclaw_resp_parse_workspace_reload(request, &storage, &result) ==
           H2_PAL_ERR_INVALID_ARG);
    assert(h2_gizclaw_resp_parse_workspace_reload_with_options(
               request, &storage, &result) == H2_PAL_OK);
    assert(strcmp(result.workspace_name, "ws") == 0);
    assert(result.runtime_state == H2_GIZCLAW_WORKSPACE_RUNTIME_RUNNING);
    h2_gizclaw_req_release(request);
    name[0] = 'w';
    patch.input = H2_GIZCLAW_WORKSPACE_INPUT_REALTIME;
    assert(h2_gizclaw_rpc_workspace_reload_with_options(
               service, selection, mode & 2u ? &patch : NULL, 1234u, &storage,
               &result) == H2_PAL_OK &&
           mock.request_matches);
    h2_gizclaw_session_state_t core;
    assert(h2_gizclaw_session_snapshot(session, &core) == H2_PAL_OK);
    assert(core.conversation == H2_GIZCLAW_SESSION_CONVERSATION_IDLE);
    assert(strcmp(core.current_workspace, "ws") == 0);
    if (mode & 2u) {
      assert(core.parameters.input == H2_GIZCLAW_WORKSPACE_INPUT_REALTIME);
      assert(core.parameters.initiative ==
             H2_GIZCLAW_CONVERSATION_INITIATIVE_AGENT);
      assert(core.parameters.has_tts_speech_rate_percent &&
             core.parameters.tts_speech_rate_percent == 70);
    }
  }
  /* Stop is method 20 with an empty request; the status body is optional to
   * callers. It participates even when the Session has no current name. */
  for (unsigned i = 0; i < 2u; ++i) {
    static const uint8_t stopped[] = {0x0a, 0x00};
    test_contact_rpc_t stop_mock = {.expected_method = 20,
                                    .response = stopped,
                                    .response_len = sizeof(stopped)};
    workspace_test_use_single(&stop_mock);
    assert(h2_gizclaw_rpc_run_stop(service, 1234u, &storage) == H2_PAL_OK);
    assert(stop_mock.calls == 1 && stop_mock.request_matches);
    h2_gizclaw_session_state_t state;
    assert(h2_gizclaw_session_snapshot(session, &state) == H2_PAL_OK);
    assert(state.workspace == H2_GIZCLAW_SESSION_EMPTY);
    assert(state.current_workspace[0] == '\0');
  }
  /* Restore the current route for the delete cases below. */
  h2_gizclaw_workspace_activation_t restored = {
      .active_workspace_name = "ws",
      .runtime_state = H2_GIZCLAW_WORKSPACE_RUNTIME_RUNNING};
  assert(h2_gizclaw_session_workspace_begin_internal(
             session, (h2_gizclaw_str_t){"ws", 2u}, 1234u) == H2_PAL_OK);
  assert(h2_gizclaw_session_workspace_finish_internal(
             session, H2_PAL_OK, &restored, NULL, true) == H2_PAL_OK);
  /* The synchronous delete RPC participates only for the current Workspace. */
  uint8_t delete_response[128];
  size_t delete_response_len = 0u;
  assert(test_encode_workspace_delete_response(
      delete_response, sizeof(delete_response), &delete_response_len));
  static const uint8_t other_request[] = {0x0a, 5, 'o', 't', 'h', 'e', 'r'};
  static const uint8_t current_request[] = {0x0a, 2, 'w', 's'};
  test_contact_rpc_t delete_mock = {
      .expected_method = H2_GIZCLAW_RPC_SERVER_WORKSPACE_DELETE,
      .expected_request = other_request,
      .expected_request_len = sizeof(other_request),
      .response = delete_response,
      .response_len = delete_response_len};
  workspace_test_use_single(&delete_mock);
  h2_gizclaw_session_state_t before;
  h2_gizclaw_session_state_t after;
  assert(h2_gizclaw_session_snapshot(session, &before) == H2_PAL_OK);
  h2_gizclaw_workspace_t deleted;
  storage.used = 0u;
  assert(h2_gizclaw_rpc_workspace_delete(service,
                                         (h2_gizclaw_str_t){"other", 5u}, 1234u,
                                         &storage, &deleted) == H2_PAL_OK);
  assert(delete_mock.calls == 1 && delete_mock.request_matches);
  assert(h2_gizclaw_session_snapshot(session, &after) == H2_PAL_OK);
  assert(after.revision == before.revision &&
         after.workspace == H2_GIZCLAW_SESSION_READY &&
         strcmp(after.current_workspace, "ws") == 0);
  delete_mock = (test_contact_rpc_t){
      .expected_method = H2_GIZCLAW_RPC_SERVER_WORKSPACE_DELETE,
      .expected_request = current_request,
      .expected_request_len = sizeof(current_request),
      .has_error = true,
      .error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND};
  storage.used = 0u;
  assert(h2_gizclaw_rpc_workspace_delete(service, (h2_gizclaw_str_t){"ws", 2u},
                                         1234u, &storage,
                                         &deleted) == H2_PAL_ERR_NOT_FOUND);
  assert(delete_mock.calls == 1 && delete_mock.request_matches);
  assert(h2_gizclaw_session_snapshot(session, &after) == H2_PAL_OK);
  assert(after.workspace == H2_GIZCLAW_SESSION_FAILED &&
         after.last_error == H2_PAL_ERR_NOT_FOUND &&
         after.error_stage == H2_GIZCLAW_SESSION_BLOCK_WORKSPACE &&
         strcmp(after.current_workspace, "ws") == 0);
  delete_mock = (test_contact_rpc_t){
      .expected_method = H2_GIZCLAW_RPC_SERVER_WORKSPACE_DELETE,
      .expected_request = current_request,
      .expected_request_len = sizeof(current_request),
      .response = delete_response,
      .response_len = delete_response_len};
  storage.used = 0u;
  assert(h2_gizclaw_rpc_workspace_delete(service, (h2_gizclaw_str_t){"ws", 2u},
                                         1234u, &storage,
                                         &deleted) == H2_PAL_OK);
  assert(delete_mock.calls == 1 && delete_mock.request_matches);
  assert(h2_gizclaw_session_snapshot(session, &after) == H2_PAL_OK);
  assert(after.workspace == H2_GIZCLAW_SESSION_EMPTY &&
         after.last_error == H2_PAL_OK && after.current_workspace[0] == '\0' &&
         after.workflow_name[0] == '\0' && !after.parameters.has_input &&
         !after.parameters.has_initiative);
  assert(h2_gizclaw_session_close(session) == H2_PAL_OK);
  delete_mock.calls = 0;
  storage.used = 0u;
  assert(h2_gizclaw_rpc_workspace_delete(service, (h2_gizclaw_str_t){"ws", 2u},
                                         1234u, &storage,
                                         &deleted) == H2_PAL_ERR_CLOSED);
  assert(delete_mock.calls == 0);
  h2_gizclaw_req_t* request = NULL;
  h2_gizclaw_workspace_parameters_patch_t bad = {.has_input = true,
                                                 .input = 99};
  assert(h2_gizclaw_req_create_workspace_reload_with_options(
             service, 1u, (h2_gizclaw_str_t){0}, &bad, 1234u, &request) ==
             H2_PAL_ERR_INVALID_ARG &&
         request == NULL);
  /* The rate range is enforced on this entry point too, and the accepted
   * boundaries must still pass admission. */
  const int32_t rates[] = {49, 201, 0, -1};
  for (size_t i = 0; i < sizeof(rates) / sizeof(rates[0]); ++i) {
    const h2_gizclaw_workspace_parameters_patch_t rate = {
        .has_tts_speech_rate_percent = true,
        .tts_speech_rate_percent = rates[i]};
    assert(h2_gizclaw_req_create_workspace_reload_with_options(
               service, 1u, (h2_gizclaw_str_t){0}, &rate, 1234u, &request) ==
               H2_PAL_ERR_INVALID_ARG &&
           request == NULL);
  }
  assert(h2_gizclaw_req_create_workspace_reload_with_options(
             service, 1u, (h2_gizclaw_str_t){NULL, 2}, NULL, 1234u, &request) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_req_create_workspace_reload_with_options(
             service, 1u, (h2_gizclaw_str_t){0}, NULL, 0u, &request) ==
         H2_PAL_ERR_INVALID_ARG);
  /* A workspace RPC owns this reference before entering the Session mutex.
   * Destruction must not free it in that admission window. */
  h2_gizclaw_session_t* borrowed = NULL;
  assert(h2_gizclaw_service_acquire_session_internal(service, &borrowed) ==
         H2_PAL_OK);
  assert(borrowed == session);
  assert(h2_gizclaw_session_destroy(&session) == H2_PAL_ERR_BUSY);
  assert(session == borrowed);
  h2_gizclaw_service_release_session_internal(service);
  assert(h2_gizclaw_session_destroy(&session) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_workspace_selection_boundaries(void) {
  static const uint8_t payload[] = {0x0a, 4, 0x0a, 2, 'w', 's'};
  for (unsigned reload = 0u; reload < 2u; ++reload) {
    for (unsigned mode = 0u; mode < 8u; ++mode) {
      test_env_t env;
      h2_gizclaw_service_t* service = create_profile_service(&env);
      /* PeerRunWorkspaceState.workspace_name is field 13, not active field 1.
       */
      uint8_t response[] = {0x0a, 6, 0x6a, 2, 'w', 's', 0x40, 2};
      if (mode == 2u) response[0] = 0xff;
      if (mode == 3u) response[5] = 'x';
      test_contact_rpc_t mock = {
          .expected_method = reload ? H2_GIZCLAW_RPC_SERVER_RUN_WORKSPACE_RELOAD
                                    : H2_GIZCLAW_RPC_SERVER_RUN_WORKSPACE_SET,
          .expected_request = reload ? NULL : payload,
          .expected_request_len = reload ? 0u : sizeof(payload),
          .response = response,
          .response_len = sizeof(response),
          .has_error = mode == 4u || mode == 5u,
          .error_code = mode == 4u ? H2_GIZCLAW_RPC_ERROR_NOT_FOUND
                                   : H2_GIZCLAW_RPC_ERROR_UNIMPLEMENTED,
      };
      workspace_test_use_single(&mock);
      h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
      char name[] = "ws";
      h2_gizclaw_req_t* request = NULL;
      assert((reload ? h2_gizclaw_req_create_workspace_reload(service, 1u,
                                                              1234u, &request)
                     : h2_gizclaw_req_create_workspace_activate(
                           service, 1u, (h2_gizclaw_str_t){name, 2u}, 1234u,
                           &request)) == H2_PAL_OK);
      name[0] = 'X'; /* CREATE must already own the selected name. */
      assert(mock.calls == 0);
      if (mode != 7u) {
        if (mode == 6u) h2_atomic_store(&env.connect_gate, false);
        assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
        assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
        if (mode == 6u) {
          assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
          h2_atomic_store(&env.connect_gate, true);
        }
        const int result = mode == 4u   ? H2_PAL_ERR_NOT_FOUND
                           : mode == 5u ? H2_GIZCLAW_ERR_REMOTE
                           : mode == 6u ? H2_PAL_ERR_CLOSED
                                        : H2_PAL_OK;
        assert(h2_gizclaw_req_wait(request, 2000u) == result);
        assert(h2_gizclaw_req_wait(request, 0u) == result);
        uint8_t bytes[256] = {0x51, 0x52, 0x53};
        h2_gizclaw_resp_storage_t storage = {
            .data = bytes,
            .capacity = mode == 1u ? 4u : sizeof(bytes),
            .used = 3u};
        h2_gizclaw_workspace_activation_t value;
        memset(&value, 0xa5, sizeof(value));
        const int parsed = mode == 1u              ? H2_PAL_ERR_NO_SPACE
                           : mode == 2u            ? H2_PAL_ERR_FORMAT
                           : mode == 3u && !reload ? H2_PAL_ERR_INVALID_STATE
                                                   : result;
        const int actual = reload ? h2_gizclaw_resp_parse_workspace_reload(
                                        request, &storage, &value)
                                  : h2_gizclaw_resp_parse_workspace_activate(
                                        request, &storage, &value);
        if (actual != parsed)
          fprintf(stderr, "selection reload=%u mode=%u got=%d expected=%d\n",
                  reload, mode, actual, parsed);
        assert(actual == parsed);
        if (parsed != H2_PAL_OK)
          assert(storage.used == 3u && value.workspace_name == NULL);
        else
          assert(value.runtime_state == H2_GIZCLAW_WORKSPACE_RUNTIME_STARTING);
        assert(bytes[0] == 0x51 && bytes[1] == 0x52 && bytes[2] == 0x53);
        assert(mode == 6u ? mock.calls == 0
                          : mock.calls == 1 && mock.request_matches);
      }
      h2_gizclaw_req_release(request);
      assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
      assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
      h2_gizclaw_async_rpc_test_set_ops(NULL);
    }
  }
}

static bool test_encode_contact_response_with_name(uint8_t* buffer,
                                                   size_t capacity,
                                                   const char* display_name,
                                                   size_t display_name_len,
                                                   size_t* out_len) {
  gizclaw_rpc_v1_ContactPutResponse response =
      gizclaw_rpc_v1_ContactPutResponse_init_zero;
  test_contact_text_t text[] = {
      {.data = "2026-07-27T00:00:00Z", .len = 20u},
      {.data = display_name, .len = display_name_len},
      {.data = "contact-1", .len = 9u},
      {.data = "+8613900000000", .len = 14u},
      {.data = "2026-07-27T00:01:00Z", .len = 20u},
  };
  response.has_value = true;
  response.value.created_at.funcs.encode = test_encode_contact_text;
  response.value.created_at.arg = &text[0];
  response.value.display_name.funcs.encode = test_encode_contact_text;
  response.value.display_name.arg = &text[1];
  response.value.name.funcs.encode = test_encode_contact_text;
  response.value.name.arg = &text[2];
  response.value.phone_number.funcs.encode = test_encode_contact_text;
  response.value.phone_number.arg = &text[3];
  response.value.updated_at.funcs.encode = test_encode_contact_text;
  response.value.updated_at.arg = &text[4];
  pb_ostream_t stream = pb_ostream_from_buffer(buffer, capacity);
  if (!pb_encode(&stream, gizclaw_rpc_v1_ContactPutResponse_fields,
                 &response)) {
    return false;
  }
  *out_len = stream.bytes_written;
  return true;
}

static bool test_encode_contact_response(uint8_t* buffer, size_t capacity,
                                         size_t* out_len) {
  return test_encode_contact_response_with_name(buffer, capacity, "Alice", 5u,
                                                out_len);
}

static void test_contact_mutation_requests(void) {
  int fails = 0;
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  uint8_t buffer[8192];
  h2_gizclaw_resp_storage_t storage = {.data = buffer,
                                       .capacity = sizeof(buffer)};
  uint8_t response[128];
  size_t response_len = 0u;
  fails += workspace_expect(
      test_encode_contact_response(response, sizeof(response), &response_len),
      "contact mutation response fixture encodes");
  const uint8_t put_request[] = {
      0x0a, 0x05, 'A', 'l', 'i', 'c', 'e',  0x12, 0x09, 'c', 'o', 'n',
      't',  'a',  'c', 't', '-', '1', 0x1a, 0x0e, '+',  '8', '6', '1',
      '3',  '9',  '0', '0', '0', '0', '0',  '0',  '0',  '0',
  };
  test_contact_rpc_t mock = {
      .expected_method = H2_GIZCLAW_RPC_SERVER_CONTACT_PUT,
      .expected_request = put_request,
      .expected_request_len = sizeof(put_request),
      .response = response,
      .response_len = response_len,
  };
  workspace_test_use_single(&mock);
  h2_gizclaw_contact_t contact = {0};
  fails += workspace_expect(
      h2_gizclaw_rpc_contact_put(
          service, (h2_gizclaw_str_t){.data = "contact-1", .len = 9u},
          (h2_gizclaw_str_t){.data = "Alice", .len = 5u},
          (h2_gizclaw_str_t){.data = "+8613900000000", .len = 14u}, 1234u,
          &storage, &contact) == H2_PAL_OK,
      "contact put accepts mocked RPC response");
  fails += workspace_expect(
      mock.calls == 1 && mock.request_matches &&
          strcmp(contact.name, "contact-1") == 0 &&
          strcmp(contact.display_name, "Alice") == 0 &&
          strcmp(contact.phone_number, "+8613900000000") == 0 &&
          strcmp(contact.created_at, "2026-07-27T00:00:00Z") == 0 &&
          strcmp(contact.updated_at, "2026-07-27T00:01:00Z") == 0,
      "contact put maps request and owns decoded response");
  storage.used = 0u;
  memset(&contact, 0, sizeof(contact));
  fails += workspace_expect(
      contact.name == NULL && contact.display_name == NULL &&
          contact.phone_number == NULL && contact.created_at == NULL &&
          contact.updated_at == NULL,
      "contact put response releases owned strings");

  const uint8_t delete_request[] = {
      0x0a, 0x09, 'c', 'o', 'n', 't', 'a', 'c', 't', '-', '1',
  };
  mock = (test_contact_rpc_t){
      .expected_method = H2_GIZCLAW_RPC_SERVER_CONTACT_GET,
      .expected_request = delete_request,
      .expected_request_len = sizeof(delete_request),
      .response = response,
      .response_len = response_len,
  };
  fails += workspace_expect(
      h2_gizclaw_rpc_contact_get(
          service, (h2_gizclaw_str_t){.data = "contact-1", .len = 9u}, 1234u,
          &storage, &contact) == H2_PAL_OK,
      "contact get accepts mocked RPC response");
  fails +=
      workspace_expect(mock.calls == 1 && mock.request_matches &&
                           strcmp(contact.name, "contact-1") == 0,
                       "contact get maps stable name and decodes response");
  storage.used = 0u;
  memset(&contact, 0, sizeof(contact));

  mock = (test_contact_rpc_t){
      .expected_method = H2_GIZCLAW_RPC_SERVER_CONTACT_GET,
      .expected_request = delete_request,
      .expected_request_len = sizeof(delete_request),
      .has_error = true,
      .error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND,
  };
  contact.name = (char*)0x1;
  fails += workspace_expect(
      h2_gizclaw_rpc_contact_get(
          service, (h2_gizclaw_str_t){.data = "contact-1", .len = 9u}, 1234u,
          &storage, &contact) == H2_PAL_ERR_NOT_FOUND &&
          contact.name == NULL,
      "contact get maps RPC not found and clears output");

  mock = (test_contact_rpc_t){
      .expected_method = H2_GIZCLAW_RPC_SERVER_CONTACT_DELETE,
      .expected_request = delete_request,
      .expected_request_len = sizeof(delete_request),
      .response = response,
      .response_len = response_len,
  };
  fails += workspace_expect(
      h2_gizclaw_rpc_contact_delete(
          service, (h2_gizclaw_str_t){.data = "contact-1", .len = 9u}, 1234u,
          &storage, &contact) == H2_PAL_OK,
      "contact delete accepts mocked RPC response");
  fails += workspace_expect(mock.calls == 1 && mock.request_matches &&
                                strcmp(contact.name, "contact-1") == 0,
                            "contact delete maps request and decodes response");
  storage.used = 0u;
  memset(&contact, 0, sizeof(contact));

  const uint8_t malformed_response[] = {0x0a, 0x01, 0xff};
  mock = (test_contact_rpc_t){
      .expected_method = H2_GIZCLAW_RPC_SERVER_CONTACT_DELETE,
      .expected_request = delete_request,
      .expected_request_len = sizeof(delete_request),
      .response = malformed_response,
      .response_len = sizeof(malformed_response),
  };
  fails += workspace_expect(
      h2_gizclaw_rpc_contact_delete(
          service, (h2_gizclaw_str_t){.data = "contact-1", .len = 9u}, 1234u,
          &storage, &contact) == H2_PAL_ERR_FORMAT,
      "contact delete rejects malformed mocked response");
  fails += workspace_expect(
      mock.calls == 1 && mock.request_matches && contact.name == NULL &&
          contact.display_name == NULL && contact.phone_number == NULL &&
          contact.created_at == NULL && contact.updated_at == NULL,
      "malformed contact response releases partial ownership");

  char oversized_name[H2_GIZCLAW_CONTACT_DISPLAY_NAME_MAX_BYTES + 1u];
  memset(oversized_name, 'A', sizeof(oversized_name));
  uint8_t oversized_response[512];
  size_t oversized_response_len = 0u;
  fails += workspace_expect(
      test_encode_contact_response_with_name(
          oversized_response, sizeof(oversized_response), oversized_name,
          sizeof(oversized_name), &oversized_response_len),
      "oversized contact response fixture encodes");
  mock = (test_contact_rpc_t){
      .expected_method = H2_GIZCLAW_RPC_SERVER_CONTACT_GET,
      .expected_request = delete_request,
      .expected_request_len = sizeof(delete_request),
      .response = oversized_response,
      .response_len = oversized_response_len,
  };
  fails += workspace_expect(
      h2_gizclaw_rpc_contact_get(
          service, (h2_gizclaw_str_t){.data = "contact-1", .len = 9u}, 1234u,
          &storage, &contact) == H2_PAL_ERR_FORMAT,
      "contact get rejects an oversized decoded field");
  fails += workspace_expect(
      mock.calls == 1 && contact.name == NULL && contact.display_name == NULL &&
          contact.phone_number == NULL && contact.created_at == NULL &&
          contact.updated_at == NULL,
      "oversized contact response releases partial ownership");
  assert(fails == 0);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_contact_and_group_public_paths(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  uint8_t buffer[8192];
  h2_gizclaw_resp_storage_t storage = {.data = buffer,
                                       .capacity = sizeof(buffer)};
  h2_gizclaw_req_t* request = NULL;
  h2_gizclaw_contact_t snapshot = {0};
  test_contact_rpc_t mock;
  workspace_test_use_single(&mock);
  {
    char text[] = "x";
    static const uint8_t input[] = {0x0a, 1, 'x', 0x10, 1};
    static const uint8_t response[] = {0x12, 3, 0x1a, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_CONTACT_LIST,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_contact_page_t value;
    assert(h2_gizclaw_req_create_contact_list(service, 1u,
                                              (h2_gizclaw_str_t){text, 1u}, 1u,
                                              1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_contact_list(request, &storage, &value) ==
           H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_contact_list(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    assert(h2_gizclaw_resp_parse_contact_list(request, &storage, &value) ==
           H2_PAL_OK);
    assert(strcmp(value.items[0].name, "x") == 0);

    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_contact_list(service, (h2_gizclaw_str_t){text, 1u},
                                       1u, 1234u, &storage,
                                       &value) == H2_PAL_OK);
    /* A page exceeding the requested limit must not escape or consume storage.
     */
    static const uint8_t too_many[] = {0x12, 3, 0x1a, 1, 'x',
                                       0x12, 3, 0x1a, 1, 'x'};
    mock.response = too_many;
    mock.response_len = sizeof(too_many);
    size_t checkpoint = storage.used;
    assert(h2_gizclaw_rpc_contact_list(service, (h2_gizclaw_str_t){text, 1u},
                                       1u, 1234u, &storage,
                                       &value) == H2_PAL_ERR_FORMAT);
    assert(value.count == 0u && storage.used == checkpoint);
    static const uint8_t bad_cursor[] = {0x08, 1, 0x1a, 2, 0xc0, 0x80};
    mock.response = bad_cursor;
    mock.response_len = sizeof(bad_cursor);
    assert(h2_gizclaw_rpc_contact_list(service, (h2_gizclaw_str_t){text, 1u},
                                       1u, 1234u, &storage,
                                       &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
  }
  {
    char text[] = "x";
    static const uint8_t input[] = {0x0a, 1, 'x'};
    static const uint8_t response[] = {0x0a, 3, 0x1a, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_CONTACT_GET,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_contact_t value;
    assert(h2_gizclaw_req_create_contact_get(service, 1u,
                                             (h2_gizclaw_str_t){text, 1u},
                                             1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_contact_get(request, &storage, &value) ==
           H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_contact_get(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    assert(h2_gizclaw_resp_parse_contact_get(request, &storage, &value) ==
           H2_PAL_OK);
    assert(strcmp(value.name, "x") == 0);
    snapshot = value;
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_contact_get(service, (h2_gizclaw_str_t){text, 1u},
                                      1234u, &storage, &value) == H2_PAL_OK);
  }
  {
    char text[] = "x";
    static const uint8_t input[] = {0x0a, 1, 'x', 0x12, 1, 'D', 0x1a, 1, 'P'};
    static const uint8_t response[] = {0x0a, 3, 0x1a, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_CONTACT_CREATE,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_contact_t value;
    assert(h2_gizclaw_req_create_contact_create(
               service, 1u, (h2_gizclaw_str_t){text, 1u},
               (h2_gizclaw_str_t){"D", 1u}, (h2_gizclaw_str_t){"P", 1u}, 1234u,
               &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_contact_create(request, &storage, &value) ==
           H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_contact_create(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    assert(h2_gizclaw_resp_parse_contact_create(request, &storage, &value) ==
           H2_PAL_OK);
    assert(strcmp(value.name, "x") == 0);
    snapshot = value;
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_contact_create(service, (h2_gizclaw_str_t){text, 1u},
                                         (h2_gizclaw_str_t){"D", 1u},
                                         (h2_gizclaw_str_t){"P", 1u}, 1234u,
                                         &storage, &value) == H2_PAL_OK);
  }
  {
    char text[] = "x";
    static const uint8_t input[] = {0x0a, 1, 'D', 0x12, 1, 'x', 0x1a, 1, 'P'};
    static const uint8_t response[] = {0x0a, 3, 0x1a, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_CONTACT_PUT,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_contact_t value;
    assert(h2_gizclaw_req_create_contact_put(
               service, 1u, (h2_gizclaw_str_t){text, 1u},
               (h2_gizclaw_str_t){"D", 1u}, (h2_gizclaw_str_t){"P", 1u}, 1234u,
               &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_contact_put(request, &storage, &value) ==
           H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_contact_put(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    assert(h2_gizclaw_resp_parse_contact_put(request, &storage, &value) ==
           H2_PAL_OK);
    assert(strcmp(value.name, "x") == 0);
    snapshot = value;
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_contact_put(service, (h2_gizclaw_str_t){text, 1u},
                                      (h2_gizclaw_str_t){"D", 1u},
                                      (h2_gizclaw_str_t){"P", 1u}, 1234u,
                                      &storage, &value) == H2_PAL_OK);
  }
  {
    char text[] = "x";
    static const uint8_t input[] = {0x0a, 1, 'x'};
    static const uint8_t response[] = {0x0a, 3, 0x1a, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_CONTACT_DELETE,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_contact_t value;
    assert(h2_gizclaw_req_create_contact_delete(service, 1u,
                                                (h2_gizclaw_str_t){text, 1u},
                                                1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_contact_delete(request, &storage, &value) ==
           H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_contact_delete(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    assert(h2_gizclaw_resp_parse_contact_delete(request, &storage, &value) ==
           H2_PAL_OK);
    assert(strcmp(value.name, "x") == 0);
    snapshot = value;
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_contact_delete(service, (h2_gizclaw_str_t){text, 1u},
                                         1234u, &storage, &value) == H2_PAL_OK);
  }
  {
    char text[] = "x";
    static const uint8_t input[] = {0x0a, 1, 'x', 0x10, 1};
    static const uint8_t response[] = {0x12, 3, 0x32, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_LIST,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_friend_group_page_t value;
    assert(h2_gizclaw_req_create_friend_group_list(
               service, 1u, (h2_gizclaw_str_t){text, 1u}, 1u, 1234u,
               &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_group_list(request, &storage, &value) ==
           H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_group_list(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    assert(h2_gizclaw_resp_parse_friend_group_list(request, &storage, &value) ==
           H2_PAL_OK);
    assert(strcmp(value.items[0].name, "x") == 0);

    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_group_list(
               service, (h2_gizclaw_str_t){text, 1u}, 1u, 1234u, &storage,
               &value) == H2_PAL_OK);
    /* A page exceeding the requested limit must not escape or consume storage.
     */
    static const uint8_t too_many[] = {0x12, 3, 0x32, 1, 'x',
                                       0x12, 3, 0x32, 1, 'x'};
    mock.response = too_many;
    mock.response_len = sizeof(too_many);
    size_t checkpoint = storage.used;
    assert(h2_gizclaw_rpc_friend_group_list(
               service, (h2_gizclaw_str_t){text, 1u}, 1u, 1234u, &storage,
               &value) == H2_PAL_ERR_FORMAT);
    assert(value.count == 0u && storage.used == checkpoint);
    static const uint8_t bad_cursor[] = {0x08, 1, 0x1a, 2, 0xc0, 0x80};
    mock.response = bad_cursor;
    mock.response_len = sizeof(bad_cursor);
    assert(h2_gizclaw_rpc_friend_group_list(
               service, (h2_gizclaw_str_t){text, 1u}, 1u, 1234u, &storage,
               &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
  }
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  assert(strcmp(snapshot.name, "x") == 0);
}

static int retry_rpc_start(h2_gizclaw_client_t* client,
                           h2_gizclaw_rpc_method_t method,
                           h2_gizclaw_rpc_bytes_t payload, uint32_t timeout_ms,
                           h2_gizclaw_rpc_request_t** out_request) {
  assert(client == (h2_gizclaw_client_t*)s_env);
  assert(method == H2_GIZCLAW_RPC_SERVER_INFO_GET && payload.len == 0u);
  assert(timeout_ms == 1234u - h2_atomic_load(&s_env->clock_ms));
  unsigned attempt = h2_atomic_fetch_add(&s_env->rpc_start_count, 1u);
  *out_request = NULL;
  if (s_env->retry_mode != 0u || attempt < 2u) {
    if (s_env->retry_mode != 2u) h2_atomic_fetch_add(&s_env->clock_ms, 100u);
    return H2_PAL_ERR_WOULD_BLOCK;
  }
  *out_request = (h2_gizclaw_rpc_request_t*)s_env;
  return H2_PAL_OK;
}

static void test_req_start_backpressure_deadline_and_cancel(void) {
  static const h2_gizclaw_async_rpc_ops_t ops = {.start = retry_rpc_start,
                                                 .result = fake_profile_result,
                                                 .cancel = fake_rpc_cancel,
                                                 .destroy = fake_rpc_destroy};
  static const h2_pal_time_vtable_t tv = {
      .get_monotonic_ms = fake_req_clock,
      .get_wall_ms = fake_valid_wall,
      .get_wall_status = fake_valid_wall_status};
  for (unsigned mode = 0; mode < 4u; ++mode) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    const h2_pal_time_api_t time = {.user = &env, .vtable = &tv};
    /* Missing monotonic time remains an RPC error; signaling has valid UTC. */
    static const h2_pal_time_vtable_t wall_only_vtable = {
        .get_wall_ms = fake_valid_wall,
        .get_wall_status = fake_valid_wall_status};
    const h2_pal_time_api_t wall_only = {.vtable = &wall_only_vtable};
    service->client_config.time = mode == 3u ? &wall_only : &time;
    env.retry_mode = mode;
    h2_gizclaw_async_rpc_test_set_ops(&ops);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_profile_get(service, 1u, 1234u, &request) ==
           H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    if (mode == 2u) {
      wait_for_count(&env.rpc_start_count, 2u);
      assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
    }
    const h2_pal_result_t rc = h2_gizclaw_req_wait(request, 2000u);
    if (mode == 0u) {
      assert(rc == H2_PAL_OK && h2_atomic_load(&env.rpc_start_count) == 3u);
      h2_gizclaw_profile_t profile;
      assert(h2_gizclaw_resp_parse_profile_get(request, &profile) == H2_PAL_OK);
    } else if (mode == 1u) {
      assert(rc == H2_PAL_ERR_TIMEOUT &&
             h2_atomic_load(&env.rpc_start_count) == 13u);
    } else if (mode == 2u) {
      assert(rc == H2_PAL_ERR_CLOSED);
    } else {
      assert(rc != H2_PAL_OK && rc != H2_PAL_ERR_WOULD_BLOCK &&
             rc != H2_PAL_ERR_TIMEOUT);
      assert(h2_atomic_load(&env.rpc_start_count) == 1u);
    }
    assert(h2_atomic_load(&env.rpc_destroy_count) == (mode == 0u ? 1u : 0u));
    h2_gizclaw_req_release(request);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

static void test_social_ping_request_paths(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  test_contact_rpc_t mock;
  workspace_test_use_single(&mock);
  h2_gizclaw_req_t* request = NULL;
  h2_gizclaw_social_ping_t ping;
  static const uint8_t input[] = {0x0a, 1, 'x'};
  static const uint8_t delivered[] = {0x08, 1, 0x10, 1};
  static const uint8_t not_online[] = {0x08, 2};
  static const uint8_t rate_limited[] = {0x08, 3, 0x18, 60};
  static const uint8_t group_delivered[] = {0x08, 1, 0x10, 5};
  for (unsigned group = 0u; group < 2u; ++group) {
    mock = (test_contact_rpc_t){
        .expected_method = group ? H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_PING
                                 : H2_GIZCLAW_RPC_SERVER_FRIEND_PING,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = group ? group_delivered : delivered,
        .response_len = group ? sizeof(group_delivered) : sizeof(delivered)};
    char text[] = "x";
    const h2_gizclaw_str_t name = {text, 1u};
    assert((group ? h2_gizclaw_req_create_friend_group_ping(service, 1u, name,
                                                            1234u, &request)
                  : h2_gizclaw_req_create_friend_ping(service, 1u, name, 1234u,
                                                      &request)) == H2_PAL_OK);
    /* Create copies the name and sends nothing; parsing needs a response. */
    text[0] = 'y';
    assert(mock.calls == 0);
    assert((group ? h2_gizclaw_resp_parse_friend_group_ping(request, &ping)
                  : h2_gizclaw_resp_parse_friend_ping(request, &ping)) ==
           H2_PAL_ERR_INVALID_STATE);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert((group ? h2_gizclaw_resp_parse_friend_group_ping(request, &ping)
                  : h2_gizclaw_resp_parse_friend_ping(request, &ping)) ==
           H2_PAL_OK);
    assert(ping.result == H2_GIZCLAW_SOCIAL_PING_RESULT_DELIVERED &&
           ping.delivered_count == (group ? 5u : 1u) &&
           !ping.has_retry_after_seconds);
    /* The typed parser rejects a request of the other kind. */
    assert((group ? h2_gizclaw_resp_parse_friend_ping(request, &ping)
                  : h2_gizclaw_resp_parse_friend_group_ping(request, &ping)) !=
           H2_PAL_OK);
    h2_gizclaw_req_release(request);
    text[0] = 'x';

    const struct {
      const uint8_t* bytes;
      size_t len;
      h2_pal_result_t rc;
      h2_gizclaw_social_ping_result_t result;
      uint32_t retry;
    } replies[] = {
        {not_online, sizeof(not_online), H2_PAL_OK,
         H2_GIZCLAW_SOCIAL_PING_RESULT_NOT_ONLINE, 0u},
        {rate_limited, sizeof(rate_limited), H2_PAL_OK,
         H2_GIZCLAW_SOCIAL_PING_RESULT_RATE_LIMITED, 60u},
    };
    for (size_t i = 0; i < sizeof(replies) / sizeof(replies[0]); ++i) {
      mock.response = replies[i].bytes;
      mock.response_len = replies[i].len;
      memset(&ping, 0xa5, sizeof(ping));
      assert(
          (group ? h2_gizclaw_rpc_friend_group_ping(service, name, 1234u, &ping)
                 : h2_gizclaw_rpc_friend_ping(service, name, 1234u, &ping)) ==
          replies[i].rc);
      assert(ping.result == replies[i].result && ping.delivered_count == 0u &&
             ping.has_retry_after_seconds == (replies[i].retry != 0u) &&
             ping.retry_after_seconds == replies[i].retry);
    }

    /* Replies that break the result contract are malformed, not guesses. */
    static const uint8_t unspecified[] = {0};
    static const uint8_t unknown[] = {0x08, 9};
    static const uint8_t delivered_none[] = {0x08, 1};
    static const uint8_t negative[] = {0x08, 1,    0x10, 0xff, 0xff, 0xff, 0xff,
                                       0xff, 0xff, 0xff, 0xff, 0xff, 0x01};
    static const uint8_t offline_count[] = {0x08, 2, 0x10, 1};
    static const uint8_t offline_retry[] = {0x08, 2, 0x18, 5};
    static const uint8_t limited_no_retry[] = {0x08, 3};
    static const uint8_t limited_zero_retry[] = {0x08, 3, 0x18, 0};
    static const uint8_t delivered_retry[] = {0x08, 1, 0x10, 1, 0x18, 5};
    static const uint8_t friend_two[] = {0x08, 1, 0x10, 2};
    const struct {
      const uint8_t* bytes;
      size_t len;
    } malformed[] = {
        {unspecified, 0u},
        {unknown, sizeof(unknown)},
        {delivered_none, sizeof(delivered_none)},
        {negative, sizeof(negative)},
        {offline_count, sizeof(offline_count)},
        {offline_retry, sizeof(offline_retry)},
        {limited_no_retry, sizeof(limited_no_retry)},
        {limited_zero_retry, sizeof(limited_zero_retry)},
        {delivered_retry, sizeof(delivered_retry)},
        {friend_two, group ? 0u : sizeof(friend_two)},
    };
    for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); ++i) {
      if (malformed[i].bytes == friend_two && group)
        continue; /* A rally may reach many devices. */
      mock.response = malformed[i].bytes;
      mock.response_len = malformed[i].len;
      memset(&ping, 0xa5, sizeof(ping));
      assert(
          (group ? h2_gizclaw_rpc_friend_group_ping(service, name, 1234u, &ping)
                 : h2_gizclaw_rpc_friend_ping(service, name, 1234u, &ping)) ==
          H2_PAL_ERR_FORMAT);
      assert(ping.result == H2_GIZCLAW_SOCIAL_PING_RESULT_UNSPECIFIED &&
             ping.delivered_count == 0u && !ping.has_retry_after_seconds);
    }
    mock.response = friend_two;
    mock.response_len = sizeof(friend_two);
    if (group) {
      assert(h2_gizclaw_rpc_friend_group_ping(service, name, 1234u, &ping) ==
                 H2_PAL_OK &&
             ping.delivered_count == 2u);
    }
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert((group
                ? h2_gizclaw_rpc_friend_group_ping(service, name, 1234u, &ping)
                : h2_gizclaw_rpc_friend_ping(service, name, 1234u, &ping)) ==
           H2_PAL_ERR_NOT_FOUND);

    /* Invalid names fail before any request exists. */
    const int calls = mock.calls;
    char long_name[257];
    memset(long_name, 'n', sizeof(long_name));
    const h2_gizclaw_str_t invalid[] = {{NULL, 0u},
                                        {"", 0u},
                                        {"\xff", 1u},
                                        {"a\0b", 3u},
                                        {long_name, group ? 256u : 256u}};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
      request = (h2_gizclaw_req_t*)1;
      assert((group ? h2_gizclaw_req_create_friend_group_ping(
                          service, 1u, invalid[i], 1234u, &request)
                    : h2_gizclaw_req_create_friend_ping(service, 1u, invalid[i],
                                                        1234u, &request)) ==
             H2_PAL_ERR_INVALID_ARG);
      assert(request == NULL);
    }
    assert((group ? h2_gizclaw_rpc_friend_group_ping(service, name, 1234u, NULL)
                  : h2_gizclaw_rpc_friend_ping(service, name, 1234u, NULL)) ==
           H2_PAL_ERR_INVALID_ARG);
    assert(mock.calls == calls);
  }
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_public_profile_request_paths(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  uint8_t buffer[4096];
  h2_gizclaw_resp_storage_t storage = {.data = buffer,
                                       .capacity = sizeof(buffer)};
  test_contact_rpc_t mock;
  workspace_test_use_single(&mock);
  /* "a" is asked twice; the Server answers each distinct key once, in order. */
  static const uint8_t input[] = {0x0a, 1, 'a', 0x0a, 1, 'b', 0x0a, 1, 'a'};
  static const uint8_t response[] = {0x0a, 10,  0x0a, 1,    'a', 0x12,
                                     2,    'A', 'l',  0x1a, 1,   'E',
                                     0x0a, 3,   0x0a, 1,    'b'};
  mock =
      (test_contact_rpc_t){.expected_method = H2_GIZCLAW_RPC_SERVER_PROFILE_GET,
                           .expected_request = input,
                           .expected_request_len = sizeof(input),
                           .response = response,
                           .response_len = sizeof(response)};
  char a[] = "a";
  h2_gizclaw_str_t keys[H2_GIZCLAW_PUBLIC_PROFILE_MAX_KEYS + 1u] = {
      {a, 1u}, {"b", 1u}, {"a", 1u}};
  h2_gizclaw_req_t* request = NULL;
  h2_gizclaw_public_profile_list_t list;
  assert(h2_gizclaw_req_create_public_profile_get(service, 1u, keys, 3u, 1234u,
                                                  &request) == H2_PAL_OK);
  a[0] = 'z';
  assert(mock.calls == 0);
  assert(h2_gizclaw_resp_parse_public_profile_get(request, &storage, &list) ==
         H2_PAL_ERR_INVALID_STATE);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
         mock.request_matches);
  assert(h2_gizclaw_resp_parse_public_profile_get(request, &storage, &list) ==
         H2_PAL_OK);
  assert(list.count == 2u);
  assert(strcmp(list.items[0].peer_public_key, "a") == 0 &&
         strcmp(list.items[0].display_name, "Al") == 0 &&
         strcmp(list.items[0].emoji, "E") == 0);
  /* A Peer that is unknown or set nothing has both fields absent. */
  assert(strcmp(list.items[1].peer_public_key, "b") == 0 &&
         list.items[1].display_name == NULL && list.items[1].emoji == NULL);
  h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 8u};
  assert(h2_gizclaw_resp_parse_public_profile_get(request, &tiny, &list) ==
             H2_PAL_ERR_NO_SPACE &&
         tiny.used == 0u && list.count == 0u && list.items == NULL);
  h2_gizclaw_req_release(request);
  a[0] = 'a';

  /* Items must be exactly the distinct keys in request order. */
  static const uint8_t swapped[] = {0x0a, 3, 0x0a, 1, 'b',
                                    0x0a, 3, 0x0a, 1, 'a'};
  static const uint8_t missing[] = {0x0a, 3, 0x0a, 1, 'a'};
  static const uint8_t repeated[] = {0x0a, 3,   0x0a, 1, 'a',  0x0a, 3,  0x0a,
                                     1,    'b', 0x0a, 3, 0x0a, 1,    'a'};
  static const uint8_t stranger[] = {0x0a, 3, 0x0a, 1, 'a',
                                     0x0a, 3, 0x0a, 1, 'c'};
  static const uint8_t bad_utf8[] = {0x0a, 3, 0x0a, 1,    'a', 0x0a, 6,
                                     0x0a, 1, 'b',  0x12, 1,   0xff};
  static const uint8_t truncated[] = {0x0a, 9, 0x0a, 1, 'a'};
  /* Embedded NULs must not shorten a field into a match or a clean name. */
  static const uint8_t nul_key[] = {0x0a, 5,    0x0a, 3,    'a', 0,
                                    'x',  0x0a, 3,    0x0a, 1,   'b'};
  static const uint8_t nul_name[] = {0x0a, 3, 0x0a, 1,    'a', 0x0a, 7,
                                     0x0a, 1, 'b',  0x12, 2,   'B',  0};
  static const uint8_t nul_emoji[] = {0x0a, 3, 0x0a, 1,    'a', 0x0a, 6,
                                      0x0a, 1, 'b',  0x1a, 1,   0};
  /* Known fields in a non-string wire type are malformed, not absent; an
   * unknown field is still skipped. */
  static const uint8_t varint_name[] = {0x0a, 3,    0x0a, 1,   'a',  0x0a,
                                        5,    0x0a, 1,    'b', 0x10, 1};
  static const uint8_t varint_emoji[] = {0x0a, 3,    0x0a, 1,   'a',  0x0a,
                                         5,    0x0a, 1,    'b', 0x18, 1};
  static const uint8_t varint_key[] = {0x0a, 3,    0x0a, 1,    'a', 0x0a,
                                       5,    0x08, 1,    0x0a, 1,   'b'};
  static const uint8_t varint_item[] = {0x0a, 3, 0x0a, 1, 'a', 0x08, 1};
  /* A 65-byte key exceeds the 64-byte bound even though it fits the wire. */
  uint8_t long_key[4 + 65] = {0x0a, 67, 0x0a, 65};
  memset(long_key + 4, 'a', 65);
  const struct {
    const uint8_t* bytes;
    size_t len;
  } malformed[] = {{swapped, sizeof(swapped)},
                   {missing, sizeof(missing)},
                   {repeated, sizeof(repeated)},
                   {stranger, sizeof(stranger)},
                   {bad_utf8, sizeof(bad_utf8)},
                   {truncated, sizeof(truncated)},
                   {nul_key, sizeof(nul_key)},
                   {nul_name, sizeof(nul_name)},
                   {nul_emoji, sizeof(nul_emoji)},
                   {long_key, sizeof(long_key)},
                   {varint_name, sizeof(varint_name)},
                   {varint_emoji, sizeof(varint_emoji)},
                   {varint_key, sizeof(varint_key)},
                   {varint_item, sizeof(varint_item)},
                   {response, 0u}};
  for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); ++i) {
    mock.response = malformed[i].bytes;
    mock.response_len = malformed[i].len;
    const size_t checkpoint = storage.used;
    assert(h2_gizclaw_rpc_public_profile_get(service, keys, 3u, 1234u, &storage,
                                             &list) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint && list.count == 0u &&
           list.items == NULL);
  }
  static const uint8_t unknown_fields[] = {0x0a, 5, 0x0a, 1, 'a', 0x20, 7,
                                           0x0a, 3, 0x0a, 1, 'b', 0x10, 9};
  mock.response = unknown_fields;
  mock.response_len = sizeof(unknown_fields);
  assert(h2_gizclaw_rpc_public_profile_get(service, keys, 3u, 1234u, &storage,
                                           &list) == H2_PAL_OK &&
         list.count == 2u && list.items[0].display_name == NULL);
  mock.response = response;
  mock.response_len = sizeof(response);
  assert(h2_gizclaw_rpc_public_profile_get(service, keys, 3u, 1234u, &storage,
                                           &list) == H2_PAL_OK &&
         list.count == 2u);
  mock.has_error = true;
  mock.error_code = H2_GIZCLAW_RPC_ERROR_INVALID_ARGUMENT;
  assert(h2_gizclaw_rpc_public_profile_get(service, keys, 3u, 1234u, &storage,
                                           &list) == H2_GIZCLAW_ERR_REMOTE);

  /* Key count and each key are checked before a request exists. */
  const int calls = mock.calls;
  char wide[65];
  memset(wide, 'k', sizeof(wide));
  for (size_t i = 0; i < H2_GIZCLAW_PUBLIC_PROFILE_MAX_KEYS + 1u; ++i)
    keys[i] = (h2_gizclaw_str_t){wide, 64u};
  request = NULL;
  assert(h2_gizclaw_req_create_public_profile_get(
             service, 1u, keys, H2_GIZCLAW_PUBLIC_PROFILE_MAX_KEYS, 1234u,
             &request) == H2_PAL_OK);
  h2_gizclaw_req_release(request);
  const struct {
    const h2_gizclaw_str_t* keys;
    size_t count;
  } bad_counts[] = {
      {NULL, 1u}, {keys, 0u}, {keys, H2_GIZCLAW_PUBLIC_PROFILE_MAX_KEYS + 1u}};
  for (size_t i = 0; i < sizeof(bad_counts) / sizeof(bad_counts[0]); ++i) {
    request = (h2_gizclaw_req_t*)1;
    assert(h2_gizclaw_req_create_public_profile_get(
               service, 1u, bad_counts[i].keys, bad_counts[i].count, 1234u,
               &request) == H2_PAL_ERR_INVALID_ARG &&
           request == NULL);
  }
  const h2_gizclaw_str_t bad_keys[] = {
      {NULL, 0u},  {"", 0u},     {NULL, 1u},      {wide, 65u},
      {"a b", 3u}, {"a\0b", 3u}, {"\xc3\xa9", 2u}};
  for (size_t i = 0; i < sizeof(bad_keys) / sizeof(bad_keys[0]); ++i) {
    keys[0] = (h2_gizclaw_str_t){"a", 1u};
    keys[1] = bad_keys[i];
    request = (h2_gizclaw_req_t*)1;
    assert(h2_gizclaw_req_create_public_profile_get(service, 1u, keys, 2u,
                                                    1234u, &request) ==
               H2_PAL_ERR_INVALID_ARG &&
           request == NULL);
  }
  assert(h2_gizclaw_rpc_public_profile_get(service, keys, 1u, 1234u, NULL,
                                           &list) == H2_PAL_ERR_INVALID_ARG);
  assert(mock.calls == calls);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_friend_public_request_paths(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  uint8_t buffer[8192];
  h2_gizclaw_resp_storage_t storage = {.data = buffer,
                                       .capacity = sizeof(buffer)};
  h2_gizclaw_req_t* request = NULL;
  test_contact_rpc_t mock;
  workspace_test_use_single(&mock);
  h2_gizclaw_invite_token_t saved_token = {0};
  {
    char text[] = "x";
    static const uint8_t input[] = {0x0a, 1, 'x', 0x10, 1};
    static const uint8_t response[] = {0x12, 3, 0x12, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_LIST,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_friend_page_t value;
    assert(h2_gizclaw_req_create_friend_list(service, 1u,
                                             (h2_gizclaw_str_t){text, 1u}, 1u,
                                             1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_list(request, &storage, &value) ==
           H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_list(request, &storage, &value) ==
           H2_PAL_OK);
    assert(strcmp(value.items[0].id, "x") == 0);
    assert(!value.items[0].has_online && !value.items[0].online &&
           value.items[0].last_seen_at == NULL && value.items[0].name == NULL &&
           value.items[0].emoji == NULL);

    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_list(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_list(service, (h2_gizclaw_str_t){text, 1u}, 1u,
                                      1234u, &storage, &value) == H2_PAL_OK);
    size_t checkpoint = storage.used;
    static const uint8_t bad_response[] = {0x0a, 1, 0xff};
    mock.response = bad_response;
    mock.response_len = sizeof(bad_response);
    assert(h2_gizclaw_rpc_friend_list(service, (h2_gizclaw_str_t){text, 1u}, 1u,
                                      1234u, &storage,
                                      &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_list(service, (h2_gizclaw_str_t){text, 1u}, 1u,
                                      1234u, &storage,
                                      &value) == H2_PAL_ERR_NOT_FOUND);
  }
  {
    /* server.friend.list presence and profile: online, last_seen_at,
     * display_name, emoji; an explicitly empty display name stays "". */
    static const uint8_t input[] = {0x10, 2};
    static const uint8_t response[] = {
        0x12, 36,   0x12, 1,   'x',  0x30, 1,   0x3a, 20,   '2',  '0',  '2',
        '6',  '-',  '0',  '9', '-',  '1',  '2', 'T',  '0',  '9',  ':',  '0',
        '0',  ':',  '0',  '0', 'Z',  0x42, 1,   'A',  0x4a, 4,    0xf0, 0x9f,
        0x90, 0xb1, 0x12, 7,   0x12, 1,    'y', 0x30, 0,    0x42, 0};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_LIST,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    storage.used = 0u;
    h2_gizclaw_friend_page_t value;
    assert(h2_gizclaw_rpc_friend_list(service, (h2_gizclaw_str_t){0}, 2u, 1234u,
                                      &storage, &value) == H2_PAL_OK);
    assert(mock.request_matches && value.count == 2u);
    const h2_gizclaw_friend_t *on = &value.items[0], *off = &value.items[1];
    assert(on->has_online && on->online &&
           strcmp(on->last_seen_at, "2026-09-12T09:00:00Z") == 0 &&
           strcmp(on->name, "A") == 0 &&
           strcmp(on->emoji, "\xf0\x9f\x90\xb1") == 0);
    assert(off->has_online && !off->online && off->last_seen_at == NULL &&
           off->name != NULL && off->name[0] == '\0' && off->emoji == NULL);
    const size_t checkpoint = storage.used;

    /* Profile text keeps the FriendInfo bounds; text fields reject NUL. */
    static const uint8_t too_long[] = {0x12, 70, 0x12, 1, 'x', 0x4a, 65};
    uint8_t long_emoji[sizeof(too_long) + 65u];
    memcpy(long_emoji, too_long, sizeof(too_long));
    memset(long_emoji + sizeof(too_long), 'e', 65u);
    static const uint8_t ok_emoji[] = {0x12, 69, 0x12, 1, 'x', 0x4a, 64};
    uint8_t max_emoji[sizeof(ok_emoji) + 64u];
    memcpy(max_emoji, ok_emoji, sizeof(ok_emoji));
    memset(max_emoji + sizeof(ok_emoji), 'e', 64u);
    static const uint8_t nul_seen[] = {0x12, 8, 0x12, 1, 'x',
                                       0x3a, 3, 'a',  0, 'b'};
    mock.response = max_emoji;
    mock.response_len = sizeof(max_emoji);
    assert(h2_gizclaw_rpc_friend_list(service, (h2_gizclaw_str_t){0}, 2u, 1234u,
                                      &storage, &value) == H2_PAL_OK);
    assert(strlen(value.items[0].emoji) == 64u);
    storage.used = checkpoint;
    mock.response = long_emoji;
    mock.response_len = sizeof(long_emoji);
    assert(h2_gizclaw_rpc_friend_list(service, (h2_gizclaw_str_t){0}, 2u, 1234u,
                                      &storage, &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint && value.items == NULL);
    mock.response = nul_seen;
    mock.response_len = sizeof(nul_seen);
    assert(h2_gizclaw_rpc_friend_list(service, (h2_gizclaw_str_t){0}, 2u, 1234u,
                                      &storage, &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint && value.items == NULL);
  }
  {
    char text[] = "x";
    static const uint8_t input[] = {0x0a, 1, 'x'};
    static const uint8_t response[] = {0x0a, 1, 'k', 0x12, 3, 0x0a, 1, 'D'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_INFO_GET,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_friend_t value;
    assert(h2_gizclaw_req_create_friend_info_get(service, 1u,
                                                 (h2_gizclaw_str_t){text, 1u},
                                                 1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_info_get(request, &storage, &value) ==
           H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_info_get(request, &storage, &value) ==
           H2_PAL_OK);
    assert(strcmp(value.id, "x") == 0);
    assert(strcmp(value.peer_public_key, "k") == 0 &&
           strcmp(value.name, "D") == 0);

    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_info_get(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_info_get(service, (h2_gizclaw_str_t){text, 1u},
                                          1234u, &storage,
                                          &value) == H2_PAL_OK);
    size_t checkpoint = storage.used;
    static const uint8_t bad_response[] = {0x0a, 1, 0xff};
    mock.response = bad_response;
    mock.response_len = sizeof(bad_response);
    assert(h2_gizclaw_rpc_friend_info_get(service, (h2_gizclaw_str_t){text, 1u},
                                          1234u, &storage,
                                          &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_info_get(service, (h2_gizclaw_str_t){text, 1u},
                                          1234u, &storage,
                                          &value) == H2_PAL_ERR_NOT_FOUND);
  }
  {
    char text[] = "x";
    static const uint8_t input[] = {0x0a, 1, 'x'};
    static const uint8_t response[] = {0x0a, 3, 0x12, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_ADD,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_friend_t value;
    assert(h2_gizclaw_req_create_friend_add(service, 1u,
                                            (h2_gizclaw_str_t){text, 1u}, 1234u,
                                            &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_add(request, &storage, &value) ==
           H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_add(request, &storage, &value) ==
           H2_PAL_OK);
    assert(strcmp(value.id, "x") == 0);

    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_add(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_add(service, (h2_gizclaw_str_t){text, 1u},
                                     1234u, &storage, &value) == H2_PAL_OK);
    size_t checkpoint = storage.used;
    static const uint8_t bad_response[] = {0x0a, 1, 0xff};
    mock.response = bad_response;
    mock.response_len = sizeof(bad_response);
    assert(h2_gizclaw_rpc_friend_add(service, (h2_gizclaw_str_t){text, 1u},
                                     1234u, &storage,
                                     &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_add(service, (h2_gizclaw_str_t){text, 1u},
                                     1234u, &storage,
                                     &value) == H2_PAL_ERR_NOT_FOUND);
  }
  {
    char text[] = "x";
    static const uint8_t input[] = {0x0a, 1, 'x'};
    static const uint8_t response[] = {0x0a, 3, 0x12, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_DELETE,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_friend_t value;
    assert(h2_gizclaw_req_create_friend_delete(service, 1u,
                                               (h2_gizclaw_str_t){text, 1u},
                                               1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_delete(request, &storage, &value) ==
           H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_delete(request, &storage, &value) ==
           H2_PAL_OK);
    assert(strcmp(value.id, "x") == 0);

    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_delete(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_delete(service, (h2_gizclaw_str_t){text, 1u},
                                        1234u, &storage, &value) == H2_PAL_OK);
    size_t checkpoint = storage.used;
    static const uint8_t bad_response[] = {0x0a, 1, 0xff};
    mock.response = bad_response;
    mock.response_len = sizeof(bad_response);
    assert(h2_gizclaw_rpc_friend_delete(service, (h2_gizclaw_str_t){text, 1u},
                                        1234u, &storage,
                                        &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_delete(service, (h2_gizclaw_str_t){text, 1u},
                                        1234u, &storage,
                                        &value) == H2_PAL_ERR_NOT_FOUND);
  }
  {
    static const uint8_t input[] = {0};
    static const uint8_t response[] = {0x0a, 1, 'e', 0x12, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_INVITE_TOKEN_GET,
        .expected_request = input,
        .expected_request_len = 0u,
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_invite_token_t value;
    assert(h2_gizclaw_req_create_friend_invite_token_get(
               service, 1u, 1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_invite_token_get(
               request, &storage, &value) == H2_PAL_ERR_INVALID_STATE);

    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_invite_token_get(request, &storage,
                                                         &value) == H2_PAL_OK);
    assert(strcmp(value.value, "x") == 0);

    saved_token = value;
    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_invite_token_get(
               request, &tiny, &value) == H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    h2_gizclaw_req_release(request);

    assert(h2_gizclaw_rpc_friend_invite_token_get(service, 1234u, &storage,
                                                  &value) == H2_PAL_OK);
    size_t checkpoint = storage.used;
    mock.response = NULL;
    mock.response_len = 0u;
    assert(h2_gizclaw_rpc_friend_invite_token_get(service, 1234u, &storage,
                                                  &value) == H2_PAL_OK);
    assert(value.value == NULL && value.expires_at == NULL &&
           storage.used == checkpoint);
    static const uint8_t bad_response[] = {0x0a, 1, 0xff};
    mock.response = bad_response;
    mock.response_len = sizeof(bad_response);
    assert(h2_gizclaw_rpc_friend_invite_token_get(service, 1234u, &storage,
                                                  &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_invite_token_get(
               service, 1234u, &storage, &value) == H2_PAL_ERR_NOT_FOUND);
  }
  {
    static const uint8_t input[] = {0};
    static const uint8_t response[] = {0x0a, 1, 'e', 0x12, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_INVITE_TOKEN_CREATE,
        .expected_request = input,
        .expected_request_len = 0u,
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_invite_token_t value;
    assert(h2_gizclaw_req_create_friend_invite_token_create(
               service, 1u, 1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_invite_token_create(
               request, &storage, &value) == H2_PAL_ERR_INVALID_STATE);

    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_invite_token_create(
               request, &storage, &value) == H2_PAL_OK);
    assert(strcmp(value.value, "x") == 0);

    saved_token = value;
    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_invite_token_create(
               request, &tiny, &value) == H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    h2_gizclaw_req_release(request);

    assert(h2_gizclaw_rpc_friend_invite_token_create(service, 1234u, &storage,
                                                     &value) == H2_PAL_OK);
    size_t checkpoint = storage.used;
    mock.response = NULL;
    mock.response_len = 0u;
    assert(h2_gizclaw_rpc_friend_invite_token_create(
               service, 1234u, &storage, &value) == H2_PAL_ERR_FORMAT);
    assert(value.value == NULL && storage.used == checkpoint);
    static const uint8_t bad_response[] = {0x0a, 1, 0xff};
    mock.response = bad_response;
    mock.response_len = sizeof(bad_response);
    assert(h2_gizclaw_rpc_friend_invite_token_create(
               service, 1234u, &storage, &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_invite_token_create(
               service, 1234u, &storage, &value) == H2_PAL_ERR_NOT_FOUND);
  }
  {
    static const uint8_t input[] = {0};
    static const uint8_t response[] = {0};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_INVITE_TOKEN_CLEAR,
        .expected_request = input,
        .expected_request_len = 0u,
        .response = response,
        .response_len = 0u};

    assert(h2_gizclaw_req_create_friend_invite_token_clear(
               service, 1u, 1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_invite_token_clear(request) ==
           H2_PAL_ERR_INVALID_STATE);

    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_invite_token_clear(request) ==
           H2_PAL_OK);

    h2_gizclaw_req_release(request);

    assert(h2_gizclaw_rpc_friend_invite_token_clear(service, 1234u) ==
           H2_PAL_OK);
    size_t checkpoint = storage.used;
    static const uint8_t bad_response[] = {0x0a, 1, 0xff};
    mock.response = bad_response;
    mock.response_len = sizeof(bad_response);
    assert(h2_gizclaw_rpc_friend_invite_token_clear(service, 1234u) ==
           H2_PAL_OK);
    assert(storage.used == checkpoint);
    mock.response_len = 1u;
    assert(h2_gizclaw_rpc_friend_invite_token_clear(service, 1234u) ==
           H2_PAL_ERR_FORMAT);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_invite_token_clear(service, 1234u) ==
           H2_PAL_ERR_NOT_FOUND);
  }

  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  assert(strcmp(saved_token.value, "x") == 0);
}

static void test_friend_group_public_request_paths(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  uint8_t buffer[16384];
  h2_gizclaw_resp_storage_t storage = {.data = buffer,
                                       .capacity = sizeof(buffer)};
  h2_gizclaw_req_t* request = NULL;
  test_contact_rpc_t mock;
  workspace_test_use_single(&mock);
  h2_gizclaw_friend_group_t saved = {0};
  {
    char text[] = "x";
    h2_gizclaw_str_t text_arg = {text, 1u};
    static const uint8_t input[] = {0x0a, 1, 'x'};
    static const uint8_t response[] = {0x0a, 6, 0x22, 1, 'D', 0x32, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_GET,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_friend_group_t value;
    assert(h2_gizclaw_req_create_friend_group_get(service, 1u, text_arg, 1234u,
                                                  &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_group_get(request, &storage, &value) ==
           H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_group_get(request, &storage, &value) ==
           H2_PAL_OK);
    assert(strcmp(value.name, "x") == 0);
    assert(strcmp(value.display_name, "D") == 0);
    saved = value;
    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_group_get(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    assert(value.name == NULL);
    /* Another method's parser must not accept this response. */
    h2_gizclaw_profile_t wrong;
    assert(h2_gizclaw_resp_parse_profile_get(request, &wrong) ==
           H2_PAL_ERR_INVALID_ARG);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_group_get(service, text_arg, 1234u, &storage,
                                           &value) == H2_PAL_OK);
    size_t checkpoint = storage.used;

    static const uint8_t truncated[] = {0x0a};
    mock.response = truncated;
    mock.response_len = sizeof(truncated);
    assert(h2_gizclaw_rpc_friend_group_get(service, text_arg, 1234u, &storage,
                                           &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_group_get(service, text_arg, 1234u, &storage,
                                           &value) == H2_PAL_ERR_NOT_FOUND);
  }
  {
    char text[] = "x";
    h2_gizclaw_str_t text_arg = {text, 1u};
    static const uint8_t input[] = {0x0a, 1, 'x', 0x12, 1, 'x', 0x1a, 1, 'x'};
    static const uint8_t response[] = {0x0a, 6, 0x22, 1, 'D', 0x32, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_CREATE,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_friend_group_t value;
    assert(h2_gizclaw_req_create_friend_group_create(service, 1u, text_arg,
                                                     text_arg, text_arg, 1234u,
                                                     &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_group_create(
               request, &storage, &value) == H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_group_create(request, &storage,
                                                     &value) == H2_PAL_OK);
    assert(strcmp(value.name, "x") == 0);
    assert(strcmp(value.display_name, "D") == 0);
    saved = value;
    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_group_create(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    assert(value.name == NULL);
    /* Another method's parser must not accept this response. */
    h2_gizclaw_profile_t wrong;
    assert(h2_gizclaw_resp_parse_profile_get(request, &wrong) ==
           H2_PAL_ERR_INVALID_ARG);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_group_create(service, text_arg, text_arg,
                                              text_arg, 1234u, &storage,
                                              &value) == H2_PAL_OK);
    size_t checkpoint = storage.used;

    static const uint8_t truncated[] = {0x0a};
    mock.response = truncated;
    mock.response_len = sizeof(truncated);
    assert(h2_gizclaw_rpc_friend_group_create(service, text_arg, text_arg,
                                              text_arg, 1234u, &storage,
                                              &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_group_create(service, text_arg, text_arg,
                                              text_arg, 1234u, &storage,
                                              &value) == H2_PAL_ERR_NOT_FOUND);
  }
  {
    char text[] = "x";
    h2_gizclaw_str_t text_arg = {text, 1u};
    static const uint8_t input[] = {0x0a, 1, 'x', 0x12, 1, 'x', 0x1a, 1, 'x'};
    static const uint8_t response[] = {0x0a, 6, 0x22, 1, 'D', 0x32, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_PUT,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_friend_group_t value;
    assert(h2_gizclaw_req_create_friend_group_put(service, 1u, text_arg,
                                                  text_arg, text_arg, 1234u,
                                                  &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_group_put(request, &storage, &value) ==
           H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_group_put(request, &storage, &value) ==
           H2_PAL_OK);
    assert(strcmp(value.name, "x") == 0);
    assert(strcmp(value.display_name, "D") == 0);
    saved = value;
    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_group_put(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    assert(value.name == NULL);
    /* Another method's parser must not accept this response. */
    h2_gizclaw_profile_t wrong;
    assert(h2_gizclaw_resp_parse_profile_get(request, &wrong) ==
           H2_PAL_ERR_INVALID_ARG);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_group_put(service, text_arg, text_arg,
                                           text_arg, 1234u, &storage,
                                           &value) == H2_PAL_OK);
    size_t checkpoint = storage.used;

    static const uint8_t truncated[] = {0x0a};
    mock.response = truncated;
    mock.response_len = sizeof(truncated);
    assert(h2_gizclaw_rpc_friend_group_put(service, text_arg, text_arg,
                                           text_arg, 1234u, &storage,
                                           &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_group_put(service, text_arg, text_arg,
                                           text_arg, 1234u, &storage,
                                           &value) == H2_PAL_ERR_NOT_FOUND);
  }
  {
    char text[] = "x";
    h2_gizclaw_str_t text_arg = {text, 1u};
    static const uint8_t input[] = {0x0a, 1, 'x'};
    static const uint8_t response[] = {0x0a, 6, 0x22, 1, 'D', 0x32, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_DELETE,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_friend_group_t value;
    assert(h2_gizclaw_req_create_friend_group_delete(
               service, 1u, text_arg, 1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_group_delete(
               request, &storage, &value) == H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_group_delete(request, &storage,
                                                     &value) == H2_PAL_OK);
    assert(strcmp(value.name, "x") == 0);
    assert(strcmp(value.display_name, "D") == 0);
    saved = value;
    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_group_delete(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    assert(value.name == NULL);
    /* Another method's parser must not accept this response. */
    h2_gizclaw_profile_t wrong;
    assert(h2_gizclaw_resp_parse_profile_get(request, &wrong) ==
           H2_PAL_ERR_INVALID_ARG);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_group_delete(service, text_arg, 1234u,
                                              &storage, &value) == H2_PAL_OK);
    size_t checkpoint = storage.used;

    static const uint8_t truncated[] = {0x0a};
    mock.response = truncated;
    mock.response_len = sizeof(truncated);
    assert(h2_gizclaw_rpc_friend_group_delete(service, text_arg, 1234u,
                                              &storage,
                                              &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_group_delete(service, text_arg, 1234u,
                                              &storage,
                                              &value) == H2_PAL_ERR_NOT_FOUND);
  }
  {
    char text[] = "x";
    h2_gizclaw_str_t text_arg = {text, 1u};
    static const uint8_t input[] = {0x0a, 1, 'x', 0x12, 1, 'x'};
    static const uint8_t response[] = {0x0a, 6, 0x22, 1, 'D', 0x32, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_JOIN,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_friend_group_t value;
    assert(h2_gizclaw_req_create_friend_group_join(
               service, 1u, text_arg, text_arg, 1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_group_join(request, &storage, &value) ==
           H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_group_join(request, &storage, &value) ==
           H2_PAL_OK);
    assert(strcmp(value.name, "x") == 0);
    assert(strcmp(value.display_name, "D") == 0);
    saved = value;
    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_group_join(request, &tiny, &value) ==
               H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    assert(value.name == NULL);
    /* Another method's parser must not accept this response. */
    h2_gizclaw_profile_t wrong;
    assert(h2_gizclaw_resp_parse_profile_get(request, &wrong) ==
           H2_PAL_ERR_INVALID_ARG);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_group_join(service, text_arg, text_arg, 1234u,
                                            &storage, &value) == H2_PAL_OK);
    size_t checkpoint = storage.used;

    static const uint8_t truncated[] = {0x0a};
    mock.response = truncated;
    mock.response_len = sizeof(truncated);
    assert(h2_gizclaw_rpc_friend_group_join(service, text_arg, text_arg, 1234u,
                                            &storage,
                                            &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_group_join(service, text_arg, text_arg, 1234u,
                                            &storage,
                                            &value) == H2_PAL_ERR_NOT_FOUND);
  }
  {
    char text[] = "x";
    h2_gizclaw_str_t text_arg = {text, 1u};
    static const uint8_t input[] = {0x0a, 1, 'x'};
    static const uint8_t response[] = {0x0a, 1, 'e', 0x12, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_INVITE_TOKEN_GET,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_invite_token_t value;
    assert(h2_gizclaw_req_create_friend_group_invite_token_get(
               service, 1u, text_arg, 1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_group_invite_token_get(
               request, &storage, &value) == H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_group_invite_token_get(
               request, &storage, &value) == H2_PAL_OK);
    assert(strcmp(value.value, "x") == 0);

    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_group_invite_token_get(
               request, &tiny, &value) == H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    assert(value.value == NULL);
    /* Another method's parser must not accept this response. */
    h2_gizclaw_profile_t wrong;
    assert(h2_gizclaw_resp_parse_profile_get(request, &wrong) ==
           H2_PAL_ERR_INVALID_ARG);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_group_invite_token_get(
               service, text_arg, 1234u, &storage, &value) == H2_PAL_OK);
    size_t checkpoint = storage.used;
    mock.response = NULL;
    mock.response_len = 0u;
    assert(h2_gizclaw_rpc_friend_group_invite_token_get(
               service, text_arg, 1234u, &storage, &value) == H2_PAL_OK);
    assert(value.value == NULL && storage.used == checkpoint);
    static const uint8_t truncated[] = {0x0a};
    mock.response = truncated;
    mock.response_len = sizeof(truncated);
    assert(h2_gizclaw_rpc_friend_group_invite_token_get(
               service, text_arg, 1234u, &storage, &value) ==
           H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_group_invite_token_get(
               service, text_arg, 1234u, &storage, &value) ==
           H2_PAL_ERR_NOT_FOUND);
  }
  {
    char text[] = "x";
    h2_gizclaw_str_t text_arg = {text, 1u};
    static const uint8_t input[] = {0x0a, 1, 'x'};
    static const uint8_t response[] = {0x0a, 1, 'e', 0x12, 1, 'x'};
    mock = (test_contact_rpc_t){
        .expected_method =
            H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_INVITE_TOKEN_CREATE,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_invite_token_t value;
    assert(h2_gizclaw_req_create_friend_group_invite_token_create(
               service, 1u, text_arg, 1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_group_invite_token_create(
               request, &storage, &value) == H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_group_invite_token_create(
               request, &storage, &value) == H2_PAL_OK);
    assert(strcmp(value.value, "x") == 0);

    h2_gizclaw_resp_storage_t tiny = {.data = buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_group_invite_token_create(
               request, &tiny, &value) == H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    assert(value.value == NULL);
    /* Another method's parser must not accept this response. */
    h2_gizclaw_profile_t wrong;
    assert(h2_gizclaw_resp_parse_profile_get(request, &wrong) ==
           H2_PAL_ERR_INVALID_ARG);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_group_invite_token_create(
               service, text_arg, 1234u, &storage, &value) == H2_PAL_OK);
    size_t checkpoint = storage.used;
    mock.response = NULL;
    mock.response_len = 0u;
    assert(h2_gizclaw_rpc_friend_group_invite_token_create(
               service, text_arg, 1234u, &storage, &value) ==
           H2_PAL_ERR_FORMAT);
    assert(value.value == NULL && storage.used == checkpoint);
    static const uint8_t truncated[] = {0x0a};
    mock.response = truncated;
    mock.response_len = sizeof(truncated);
    assert(h2_gizclaw_rpc_friend_group_invite_token_create(
               service, text_arg, 1234u, &storage, &value) ==
           H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_group_invite_token_create(
               service, text_arg, 1234u, &storage, &value) ==
           H2_PAL_ERR_NOT_FOUND);
  }
  {
    char text[] = "x";
    h2_gizclaw_str_t text_arg = {text, 1u};
    static const uint8_t input[] = {0x0a, 1, 'x'};
    static const uint8_t response[] = {0};
    mock = (test_contact_rpc_t){
        .expected_method =
            H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_INVITE_TOKEN_CLEAR,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = 0u};

    assert(h2_gizclaw_req_create_friend_group_invite_token_clear(
               service, 1u, text_arg, 1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_group_invite_token_clear(request) ==
           H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_group_invite_token_clear(request) ==
           H2_PAL_OK);

    /* Another method's parser must not accept this response. */
    h2_gizclaw_profile_t wrong;
    assert(h2_gizclaw_resp_parse_profile_get(request, &wrong) ==
           H2_PAL_ERR_INVALID_ARG);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_group_invite_token_clear(service, text_arg,
                                                          1234u) == H2_PAL_OK);
    size_t checkpoint = storage.used;
    static const uint8_t truncated[] = {0x0a};
    mock.response = truncated;
    mock.response_len = sizeof(truncated);
    assert(h2_gizclaw_rpc_friend_group_invite_token_clear(
               service, text_arg, 1234u) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_NOT_FOUND;
    assert(h2_gizclaw_rpc_friend_group_invite_token_clear(
               service, text_arg, 1234u) == H2_PAL_ERR_NOT_FOUND);
  }
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  assert(strcmp(saved.name, "x") == 0 && strcmp(saved.display_name, "D") == 0);
}

static void test_group_member_request_paths(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  uint8_t arena_buffer[16384];
  h2_gizclaw_resp_storage_t storage = {.data = arena_buffer,
                                       .capacity = sizeof(arena_buffer)};
  h2_gizclaw_req_t* request = NULL;
  test_contact_rpc_t mock;
  workspace_test_use_single(&mock);
  {
    char text[] = "x";
    h2_gizclaw_str_t text_arg = {text, 1u};
    static const uint8_t input[] = {0x0a, 1, 'x', 0x12, 1, 'x', 0x18, 1};
    static const uint8_t response[] = {0x12, 8, 0x12, 1,    'x',
                                       0x1a, 1, 'm',  0x28, 3};
    size_t response_len = sizeof(response);
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_MEMBERS_LIST,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = response_len};
    h2_gizclaw_friend_group_member_page_t value;
    assert(h2_gizclaw_req_create_friend_group_member_list(
               service, 1u, text_arg, text_arg, 1u, 1234u, &request) ==
           H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_group_member_list(
               request, &storage, &value) == H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_group_member_list(request, &storage,
                                                          &value) == H2_PAL_OK);
    assert(value.count == 1u);
    assert(strcmp(value.items[0].id, "m") == 0);
    assert(value.items[0].role == H2_GIZCLAW_FRIEND_GROUP_ROLE_MEMBER);
    h2_gizclaw_resp_storage_t tiny = {.data = arena_buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_group_member_list(
               request, &tiny, &value) == H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_group_member_list(service, text_arg, text_arg,
                                                   1u, 1234u, &storage,
                                                   &value) == H2_PAL_OK);
    const size_t checkpoint = storage.used;
    uint8_t too_many[1024];
    assert(response_len * 2u <= sizeof(too_many));
    memcpy(too_many, response, response_len);
    memcpy(too_many + response_len, response, response_len);
    mock.response = too_many;
    mock.response_len = response_len * 2u;
    assert(h2_gizclaw_rpc_friend_group_member_list(
               service, text_arg, text_arg, 1u, 1234u, &storage, &value) ==
           H2_PAL_ERR_FORMAT);
    assert(value.count == 0u && value.items == NULL &&
           storage.used == checkpoint);
    static const uint8_t bad[] = {0x0a};
    mock.response = bad;
    mock.response_len = sizeof(bad);
    assert(h2_gizclaw_rpc_friend_group_member_list(
               service, text_arg, text_arg, 1u, 1234u, &storage, &value) ==
           H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_PERMISSION_DENIED;
    assert(h2_gizclaw_rpc_friend_group_member_list(
               service, text_arg, text_arg, 1u, 1234u, &storage, &value) ==
           H2_GIZCLAW_ERR_REMOTE);
  }
  {
    /* Only members.list projects presence; absent fields support old Servers.
     */
    const h2_gizclaw_str_t group = {"x", 1u};
    static const uint8_t input[] = {0x12, 1, 'x', 0x18, 3};
    static const uint8_t response[] = {
        0x12, 30,  0x12, 1,   'x',  0x1a, 1,   'a',  0x38, 1,
        0x42, 20,  '2',  '0', '2',  '6',  '-', '0',  '9',  '-',
        '1',  '2', 'T',  '0', '9',  ':',  '0', '0',  ':',  '0',
        '0',  'Z', 0x12, 8,   0x12, 1,    'x', 0x1a, 1,    'b',
        0x38, 0,   0x12, 6,   0x12, 1,    'x', 0x1a, 1,    'c'};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_MEMBERS_LIST,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    storage.used = 0u;
    h2_gizclaw_friend_group_member_page_t value;
    assert(h2_gizclaw_rpc_friend_group_member_list(
               service, group, (h2_gizclaw_str_t){0}, 3u, 1234u, &storage,
               &value) == H2_PAL_OK);
    assert(mock.request_matches && value.count == 3u);
    const h2_gizclaw_friend_group_member_t* on = &value.items[0];
    const h2_gizclaw_friend_group_member_t* off = &value.items[1];
    const h2_gizclaw_friend_group_member_t* unknown = &value.items[2];
    assert(on->has_online && on->online &&
           strcmp(on->last_seen_at, "2026-09-12T09:00:00Z") == 0);
    assert(off->has_online && !off->online && off->last_seen_at == NULL);
    assert(!unknown->has_online && !unknown->online &&
           unknown->last_seen_at == NULL);
    const size_t checkpoint = storage.used;

    static const uint8_t prefix[] = {0x12, 72, 0x12, 1,    'x',
                                     0x1a, 1,  'm',  0x42, 64};
    uint8_t max_seen[sizeof(prefix) + 64u];
    memcpy(max_seen, prefix, sizeof(prefix));
    memset(max_seen + sizeof(prefix), 't', 64u);
    mock.response = max_seen;
    mock.response_len = sizeof(max_seen);
    assert(h2_gizclaw_rpc_friend_group_member_list(
               service, group, (h2_gizclaw_str_t){0}, 3u, 1234u, &storage,
               &value) == H2_PAL_OK);
    assert(value.count == 1u && strlen(value.items[0].last_seen_at) == 64u);
    storage.used = checkpoint;

    /* A valid first item must also be rolled back if a later item is bad. */
    static const uint8_t first[] = {0x12, 6, 0x12, 1, 'x', 0x1a, 1, 'a'};
    uint8_t bad_seen[sizeof(first) + sizeof(prefix) + 65u];
    memcpy(bad_seen, first, sizeof(first));
    memcpy(bad_seen + sizeof(first), prefix, sizeof(prefix));
    for (unsigned fault = 0u; fault < 3u; ++fault) {
      uint8_t* item = bad_seen + sizeof(first);
      const size_t len = fault == 0u ? 65u : 3u;
      item[1] = (uint8_t)(8u + len);
      item[9] = (uint8_t)len;
      memset(item + sizeof(prefix), 't', len);
      if (fault == 1u) item[sizeof(prefix) + 1u] = 0;
      if (fault == 2u) item[sizeof(prefix) + 1u] = 0xff;
      mock.response = bad_seen;
      mock.response_len = sizeof(first) + sizeof(prefix) + len;
      assert(h2_gizclaw_rpc_friend_group_member_list(
                 service, group, (h2_gizclaw_str_t){0}, 3u, 1234u, &storage,
                 &value) == H2_PAL_ERR_FORMAT);
      assert(storage.used == checkpoint && value.items == NULL &&
             value.count == 0u && value.next_cursor == NULL && !value.has_next);
    }
  }
  {
    char group[] = "x", key[] = "pk", name[] = "m";
    h2_gizclaw_str_t group_arg = {group, 1u}, key_arg = {key, 2u},
                     name_arg = {name, 1u};
    static const uint8_t input[] = {0x0a, 1,    'x', 0x12, 2, 'p',
                                    'k',  0x18, 2,   0x22, 1, 'm'};
    static const uint8_t response[] = {0x0a, 13,   0x12, 1,   'm', 0x1a, 2, 'p',
                                       'k',  0x22, 2,    'p', 'k', 0x28, 3};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_MEMBERS_ADD,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_friend_group_member_t value;
    assert(h2_gizclaw_req_create_friend_group_member_add(
               service, 1u, group_arg, key_arg, name_arg,
               H2_GIZCLAW_FRIEND_GROUP_ROLE_MEMBER, 1234u,
               &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_group_member_add(
               request, &storage, &value) == H2_PAL_ERR_INVALID_STATE);
    group[0] = key[0] = name[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_group_member_add(request, &storage,
                                                         &value) == H2_PAL_OK);
    assert(strcmp(value.id, "pk") == 0 &&
           strcmp(value.peer_public_key, "pk") == 0 &&
           strcmp(value.friend_group_name, "m") == 0);
    assert(value.role == H2_GIZCLAW_FRIEND_GROUP_ROLE_MEMBER);
    h2_gizclaw_resp_storage_t tiny = {.data = arena_buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_group_member_add(
               request, &tiny, &value) == H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    h2_gizclaw_req_release(request);
    group[0] = 'x';
    key[0] = 'p';
    name[0] = 'm';
    assert(h2_gizclaw_rpc_friend_group_member_add(
               service, group_arg, key_arg, name_arg,
               H2_GIZCLAW_FRIEND_GROUP_ROLE_MEMBER, 1234u, &storage,
               &value) == H2_PAL_OK);
    const size_t checkpoint = storage.used;

    /* The shared member decoder rejects a NUL inside any text field. */
    static const uint8_t nul_peer[] = {0x0a, 15,  0x12, 1,    'm', 0x1a,
                                       2,    'p', 'k',  0x22, 4,   'p',
                                       'k',  0,   'x',  0x28, 3};
    static const uint8_t no_value[] = {0};
    static const uint8_t bad[] = {0x0a};
    const struct {
      const uint8_t* data;
      size_t len;
    } rejected[] = {
        {nul_peer, sizeof(nul_peer)}, {no_value, 0u}, {bad, sizeof(bad)}};
    for (size_t i = 0u; i < sizeof(rejected) / sizeof(rejected[0]); ++i) {
      mock.response = rejected[i].data;
      mock.response_len = rejected[i].len;
      assert(h2_gizclaw_rpc_friend_group_member_add(
                 service, group_arg, key_arg, name_arg,
                 H2_GIZCLAW_FRIEND_GROUP_ROLE_MEMBER, 1234u, &storage,
                 &value) == H2_PAL_ERR_FORMAT);
      assert(value.id == NULL && storage.used == checkpoint);
    }

    /* Group not visible to the caller is NOT_FOUND; full group, peer group
     * limit and permission failures stay generic remote errors. */
    mock.response = response;
    mock.response_len = sizeof(response);
    mock.has_error = true;
    const struct {
      int code;
      h2_pal_result_t result;
    } errors[] = {
        {H2_GIZCLAW_RPC_ERROR_NOT_FOUND, H2_PAL_ERR_NOT_FOUND},
        {H2_GIZCLAW_RPC_ERROR_RESOURCE_EXHAUSTED, H2_GIZCLAW_ERR_REMOTE},
        {H2_GIZCLAW_RPC_ERROR_PERMISSION_DENIED, H2_GIZCLAW_ERR_REMOTE},
        {H2_GIZCLAW_RPC_ERROR_INTERNAL, H2_GIZCLAW_ERR_REMOTE},
        {H2_GIZCLAW_RPC_ERROR_ABORTED, H2_GIZCLAW_ERR_REMOTE},
    };
    for (size_t i = 0u; i < sizeof(errors) / sizeof(errors[0]); ++i) {
      mock.error_code = errors[i].code;
      assert(h2_gizclaw_rpc_friend_group_member_add(
                 service, group_arg, key_arg, name_arg,
                 H2_GIZCLAW_FRIEND_GROUP_ROLE_MEMBER, 1234u, &storage,
                 &value) == errors[i].result);
      assert(value.id == NULL && storage.used == checkpoint);
    }
    mock.error_code = H2_GIZCLAW_RPC_ERROR_RESOURCE_EXHAUSTED;
    assert(h2_gizclaw_req_create_friend_group_member_add(
               service, 2u, group_arg, key_arg, name_arg,
               H2_GIZCLAW_FRIEND_GROUP_ROLE_MEMBER, 1234u,
               &request) == H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_GIZCLAW_ERR_REMOTE);
    assert(h2_gizclaw_resp_parse_friend_group_member_add(
               request, &storage, &value) == H2_GIZCLAW_ERR_REMOTE);
    assert(value.id == NULL && storage.used == checkpoint);
    h2_gizclaw_req_release(request);
  }
  {
    h2_gizclaw_str_t group_arg = {"x", 1u}, key_arg = {"pk", 2u},
                     name_arg = {"m", 1u};
    static const uint8_t input[] = {0x0a, 1,    'x', 0x12, 2, 'p',
                                    'k',  0x18, 1,   0x22, 1, 'm'};
    static const uint8_t response[] = {0x0a, 13,   0x12, 1,   'm', 0x1a, 2, 'p',
                                       'k',  0x22, 2,    'p', 'k', 0x28, 2};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_MEMBERS_ADD,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = sizeof(response)};
    h2_gizclaw_friend_group_member_t value;
    storage.used = 0u;
    assert(h2_gizclaw_rpc_friend_group_member_add(
               service, group_arg, key_arg, name_arg,
               H2_GIZCLAW_FRIEND_GROUP_ROLE_ADMIN, 1234u, &storage,
               &value) == H2_PAL_OK);
    assert(mock.request_matches &&
           value.role == H2_GIZCLAW_FRIEND_GROUP_ROLE_ADMIN);
  }
  {
    char text[] = "x";
    h2_gizclaw_str_t text_arg = {text, 1u};
    static const uint8_t input[] = {0x0a, 1, 'x', 0x12, 1, 'x', 0x18, 2};
    /* Mutation responses ignore presence even when it is on the wire. */
    static const uint8_t response[] = {
        0x0a, 32,  0x12, 1,   'x', 0x1a, 1,   'm', 0x28, 3,   0x38, 1,
        0x42, 20,  '2',  '0', '2', '6',  '-', '0', '9',  '-', '1',  '2',
        'T',  '0', '9',  ':', '0', '0',  ':', '0', '0',  'Z'};
    size_t response_len = sizeof(response);
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_MEMBERS_PUT,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = response_len};
    h2_gizclaw_friend_group_member_t value;
    assert(h2_gizclaw_req_create_friend_group_member_put(
               service, 1u, text_arg, text_arg,
               H2_GIZCLAW_FRIEND_GROUP_ROLE_MEMBER, 1234u,
               &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_group_member_put(
               request, &storage, &value) == H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_group_member_put(request, &storage,
                                                         &value) == H2_PAL_OK);

    assert(strcmp(value.id, "m") == 0);
    assert(value.role == H2_GIZCLAW_FRIEND_GROUP_ROLE_MEMBER);
    assert(!value.has_online && !value.online && value.last_seen_at == NULL);
    h2_gizclaw_resp_storage_t tiny = {.data = arena_buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_group_member_put(
               request, &tiny, &value) == H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_group_member_put(
               service, text_arg, text_arg, H2_GIZCLAW_FRIEND_GROUP_ROLE_MEMBER,
               1234u, &storage, &value) == H2_PAL_OK);
    const size_t checkpoint = storage.used;

    static const uint8_t bad[] = {0x0a};
    mock.response = bad;
    mock.response_len = sizeof(bad);
    assert(h2_gizclaw_rpc_friend_group_member_put(
               service, text_arg, text_arg, H2_GIZCLAW_FRIEND_GROUP_ROLE_MEMBER,
               1234u, &storage, &value) == H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_PERMISSION_DENIED;
    assert(h2_gizclaw_rpc_friend_group_member_put(
               service, text_arg, text_arg, H2_GIZCLAW_FRIEND_GROUP_ROLE_MEMBER,
               1234u, &storage, &value) == H2_GIZCLAW_ERR_REMOTE);
  }
  {
    char text[] = "x";
    h2_gizclaw_str_t text_arg = {text, 1u};
    static const uint8_t input[] = {0x0a, 1, 'x', 0x12, 1, 'x'};
    static const uint8_t response[] = {0x0a, 8, 0x12, 1,    'x',
                                       0x1a, 1, 'm',  0x28, 3};
    size_t response_len = sizeof(response);
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_MEMBERS_DELETE,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = response,
        .response_len = response_len};
    h2_gizclaw_friend_group_member_t value;
    assert(h2_gizclaw_req_create_friend_group_member_delete(
               service, 1u, text_arg, text_arg, 1234u, &request) == H2_PAL_OK);
    assert(mock.calls == 0);
    assert(h2_gizclaw_resp_parse_friend_group_member_delete(
               request, &storage, &value) == H2_PAL_ERR_INVALID_STATE);
    text[0] = 'y';
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK &&
           mock.request_matches);
    assert(h2_gizclaw_resp_parse_friend_group_member_delete(
               request, &storage, &value) == H2_PAL_OK);

    assert(strcmp(value.id, "m") == 0);
    assert(value.role == H2_GIZCLAW_FRIEND_GROUP_ROLE_MEMBER);
    h2_gizclaw_resp_storage_t tiny = {.data = arena_buffer, .capacity = 1u};
    assert(h2_gizclaw_resp_parse_friend_group_member_delete(
               request, &tiny, &value) == H2_PAL_ERR_NO_SPACE &&
           tiny.used == 0u);
    h2_gizclaw_req_release(request);
    text[0] = 'x';
    assert(h2_gizclaw_rpc_friend_group_member_delete(service, text_arg,
                                                     text_arg, 1234u, &storage,
                                                     &value) == H2_PAL_OK);
    const size_t checkpoint = storage.used;

    static const uint8_t bad[] = {0x0a};
    mock.response = bad;
    mock.response_len = sizeof(bad);
    assert(h2_gizclaw_rpc_friend_group_member_delete(
               service, text_arg, text_arg, 1234u, &storage, &value) ==
           H2_PAL_ERR_FORMAT);
    assert(storage.used == checkpoint);
    mock.has_error = true;
    mock.error_code = H2_GIZCLAW_RPC_ERROR_PERMISSION_DENIED;
    assert(h2_gizclaw_rpc_friend_group_member_delete(
               service, text_arg, text_arg, 1234u, &storage, &value) ==
           H2_GIZCLAW_ERR_REMOTE);
  }
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_social_full_page_arena_growth(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  h2_gizclaw_async_rpc_test_set_ops(&workspace_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  test_contact_rpc_t mock;
  workspace_test_use_single(&mock);
  uint8_t storage_buffer[16384], payload[65536];
  h2_gizclaw_resp_storage_t storage = {.data = storage_buffer,
                                       .capacity = sizeof(storage_buffer)};
  {
    static const uint8_t item[] = {0x12, 3, 0x12, 1, 'x'};
    size_t item_len = sizeof(item);
    assert(item_len * 64u <= sizeof(payload));
    for (size_t i = 0; i < 64u; ++i)
      memcpy(payload + i * item_len, item, item_len);
    static const uint8_t input[] = {0x10, 64};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_LIST,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = payload,
        .response_len = item_len * 64u};
    storage.used = 0u;
    h2_gizclaw_friend_page_t page;
    assert(h2_gizclaw_rpc_friend_list(service, (h2_gizclaw_str_t){0}, 64u,
                                      1234u, &storage, &page) == H2_PAL_OK);
    assert(mock.request_matches && page.count == 64u);
    assert(strcmp(page.items[63].id, "x") == 0);
  }
  {
    static const uint8_t item[] = {0x12, 6, 0x12, 1, 'x', 0x1a, 1, 'm'};
    size_t item_len = sizeof(item);
    assert(item_len * 64u <= sizeof(payload));
    for (size_t i = 0; i < 64u; ++i)
      memcpy(payload + i * item_len, item, item_len);
    static const uint8_t input[] = {0x12, 1, 'x', 0x18, 64};
    mock = (test_contact_rpc_t){
        .expected_method = H2_GIZCLAW_RPC_SERVER_FRIEND_GROUP_MEMBERS_LIST,
        .expected_request = input,
        .expected_request_len = sizeof(input),
        .response = payload,
        .response_len = item_len * 64u};
    storage.used = 0u;
    h2_gizclaw_friend_group_member_page_t page;
    assert(h2_gizclaw_rpc_friend_group_member_list(
               service, (h2_gizclaw_str_t){"x", 1u}, (h2_gizclaw_str_t){0}, 64u,
               1234u, &storage, &page) == H2_PAL_OK);
    assert(mock.request_matches && page.count == 64u);
    assert(strcmp(page.items[63].id, "m") == 0);
  }
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

typedef struct download_test_wire {
  h2_gizclaw_rpc_method_t method;
  h2_gizclaw_rpc_bytes_t input;
  h2_gizclaw_rpc_stream_event_t events[8];
  size_t event_count;
  size_t next_event;
  h2_gizclaw_rpc_stream_fn receive;
  void* receive_user;
  int start_busy;
  int finish_busy;
  int start_count;
  int finish_count;
  int cancel_count;
  int destroy_count;
  int sink_result;
  uint8_t bytes[16];
  size_t bytes_written;
  bool hold;
  bool result_done;
  h2_atomic_bool_t event_received;
  pthread_t network_thread;
} download_test_wire_t;

static void download_test_wire_atomics_init(download_test_wire_t* value) {
  assert(h2_atomic_bool_init(&value->event_received, 0) == H2_ATOMIC_OK);
}

static download_test_wire_t* s_download_wire;

static int download_test_start(h2_gizclaw_client_t* client,
                               h2_gizclaw_rpc_method_t method,
                               h2_gizclaw_rpc_bytes_t payload,
                               uint32_t timeout_ms,
                               h2_gizclaw_rpc_stream_fn receive, void* user,
                               h2_gizclaw_rpc_request_t** out_request) {
  (void)client;
  download_test_wire_t* wire = s_download_wire;
  wire->network_thread = pthread_self();
  assert(method == wire->method && payload.len == wire->input.len &&
         memcmp(payload.data, wire->input.data, payload.len) == 0);
  assert(timeout_ms > 0u && timeout_ms <= 1234u);
  *out_request = NULL;
  ++wire->start_count;
  if (wire->start_count <= wire->start_busy) return H2_PAL_ERR_WOULD_BLOCK;
  wire->receive = receive;
  wire->receive_user = user;
  *out_request = (h2_gizclaw_rpc_request_t*)wire;
  return H2_PAL_OK;
}

static int download_test_finish(h2_gizclaw_rpc_request_t* request) {
  download_test_wire_t* wire = (download_test_wire_t*)request;
  assert(pthread_equal(pthread_self(), wire->network_thread));
  return ++wire->finish_count <= wire->finish_busy ? H2_PAL_ERR_WOULD_BLOCK
                                                   : H2_PAL_OK;
}

static int download_test_result(h2_gizclaw_rpc_request_t* request,
                                h2_gizclaw_rpc_response_t* out) {
  download_test_wire_t* wire = (download_test_wire_t*)request;
  assert(pthread_equal(pthread_self(), wire->network_thread));
  memset(out, 0, sizeof(*out));
  if (wire->next_event < wire->event_count) {
    int rc =
        wire->receive(wire->receive_user, &wire->events[wire->next_event++]);
    h2_atomic_store(&wire->event_received, true);
    return rc == H2_PAL_OK ? H2_PAL_ERR_WOULD_BLOCK : rc;
  }
  if (wire->hold) return H2_PAL_ERR_WOULD_BLOCK;
  wire->result_done = true;
  return H2_PAL_OK;
}

static void download_test_cancel(h2_gizclaw_rpc_request_t* request) {
  assert(request != NULL);
  ++((download_test_wire_t*)request)->cancel_count;
}

static void download_test_destroy(h2_gizclaw_rpc_request_t* request) {
  assert(request != NULL);
  ++((download_test_wire_t*)request)->destroy_count;
}

static const h2_gizclaw_async_rpc_ops_t download_test_ops = {
    .start_stream = download_test_start,
    .finish_write = download_test_finish,
    .result = download_test_result,
    .cancel = download_test_cancel,
    .destroy = download_test_destroy,
};

typedef struct track_lifetime_test {
  h2_gizclaw_service_t* service;
  h2_gizclaw_track_t track;
  h2_atomic_uint_t entered;
  h2_atomic_bool_t release_read;
  h2_atomic_bool_t release_write;
  h2_atomic_bool_t unset_done;
  h2_pal_result_t read_result;
  h2_pal_result_t write_result;
  h2_pal_result_t unset_result;
  size_t read_len;
} track_lifetime_test_t;

static void track_lifetime_test_atomics_init(track_lifetime_test_t* value) {
  assert(h2_atomic_uint_init(&value->entered, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->release_read, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->release_write, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->unset_done, 0) == H2_ATOMIC_OK);
}

static h2_pal_result_t lifetime_track_read(void* user, uint8_t* pcm,
                                           size_t capacity, size_t* out_len) {
  track_lifetime_test_t* test = user;
  assert(capacity >= 2u);
  /* Callback execution must not hold the Service mutex. */
  assert(h2_gizclaw_service_pcm_readable_internal(test->service));
  h2_atomic_fetch_add(&test->entered, 1u);
  while (!h2_atomic_load(&test->release_read)) sched_yield();
  pcm[0] = 0x12u;
  pcm[1] = 0x34u;
  *out_len = 2u;
  return H2_PAL_OK;
}

static h2_pal_result_t lifetime_track_write(void* user, const uint8_t* pcm,
                                            size_t len) {
  track_lifetime_test_t* test = user;
  assert(len == 2u && pcm[0] == 0x56u && pcm[1] == 0x78u);
  h2_atomic_fetch_add(&test->entered, 1u);
  while (!h2_atomic_load(&test->release_write)) sched_yield();
  return H2_PAL_OK;
}

static void* lifetime_read_thread(void* user) {
  track_lifetime_test_t* test = user;
  uint8_t pcm[2];
  test->read_result = h2_gizclaw_service_pcm_read_internal(
      test->service, pcm, sizeof(pcm), &test->read_len);
  assert(pcm[0] == 0x12u && pcm[1] == 0x34u);
  return NULL;
}

static void* lifetime_write_thread(void* user) {
  track_lifetime_test_t* test = user;
  const uint8_t pcm[2] = {0x56u, 0x78u};
  test->write_result =
      h2_gizclaw_service_pcm_write_internal(test->service, pcm, sizeof(pcm));
  return NULL;
}

static void* lifetime_unset_thread(void* user) {
  track_lifetime_test_t* test = user;
  test->unset_result =
      h2_gizclaw_service_unset_track(test->service, &test->track);
  h2_atomic_store(&test->unset_done, true);
  return NULL;
}

static void test_track_unset_waits_for_read_and_write(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 1u);
  track_lifetime_test_t test = {.service = service};
  track_lifetime_test_atomics_init(&test);
  const h2_gizclaw_track_vtable_t vtable = {.read = lifetime_track_read,
                                            .write = lifetime_track_write};
  test.track = (h2_gizclaw_track_t){.vtable = &vtable, .user = &test};
  assert(h2_gizclaw_service_set_track(service, &test.track) == H2_PAL_OK);
  pthread_t reader, writer, unsetter;
  assert(pthread_create(&reader, NULL, lifetime_read_thread, &test) == 0);
  assert(pthread_create(&writer, NULL, lifetime_write_thread, &test) == 0);
  wait_for_count(&test.entered, 2u);
  assert(pthread_create(&unsetter, NULL, lifetime_unset_thread, &test) == 0);
  bool unsetting = false;
  for (unsigned spin = 0u; spin < 1000000u && !unsetting; ++spin) {
    assert(h2_pal_mutex_lock(service->config.sync, service->mutex) ==
           H2_PAL_OK);
    unsetting = service->pcm_track_unsetting;
    assert(h2_pal_mutex_unlock(service->config.sync, service->mutex) ==
           H2_PAL_OK);
    sched_yield();
  }
  assert(unsetting && !h2_atomic_load(&test.unset_done));
  uint8_t pcm[2] = {0};
  size_t len = 99u;
  assert(h2_gizclaw_service_pcm_read_internal(service, pcm, sizeof(pcm),
                                              &len) == H2_PAL_ERR_CLOSED);
  assert(len == 0u);
  assert(h2_gizclaw_service_pcm_write_internal(service, pcm, sizeof(pcm)) ==
         H2_PAL_ERR_CLOSED);
  assert(h2_atomic_load(&test.entered) == 2u);
  assert(h2_gizclaw_service_set_track(service, &test.track) ==
         H2_PAL_ERR_INVALID_STATE);
  assert(h2_gizclaw_service_unset_track(service, &test.track) ==
         H2_PAL_ERR_INVALID_STATE);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
  h2_atomic_store(&test.release_read, true);
  assert(pthread_join(reader, NULL) == 0);
  assert(test.read_result == H2_PAL_OK && test.read_len == 2u);
  assert(!h2_atomic_load(&test.unset_done));
  h2_atomic_store(&test.release_write, true);
  assert(pthread_join(writer, NULL) == 0);
  assert(pthread_join(unsetter, NULL) == 0);
  assert(test.write_result == H2_PAL_OK && test.unset_result == H2_PAL_OK);
  /* No borrowed Track access after unset, even if the vtable is invalidated. */
  test.track.vtable = NULL;
  assert(h2_gizclaw_service_pcm_read_internal(service, pcm, sizeof(pcm),
                                              &len) == H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_service_pcm_write_internal(service, pcm, sizeof(pcm)) ==
         H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

typedef struct track_read_test {
  size_t len;
  h2_pal_result_t result;
} track_read_test_t;

static h2_pal_result_t boundary_track_read(void* user, uint8_t* pcm,
                                           size_t capacity, size_t* out_len) {
  (void)pcm;
  (void)capacity;
  track_read_test_t* test = user;
  *out_len = test->len;
  return test->result;
}

static void test_track_read_validation_and_rebinding(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 1u);
  track_read_test_t state = {0};
  const h2_gizclaw_track_vtable_t vtable = {.read = boundary_track_read};
  h2_gizclaw_track_t track = {.vtable = &vtable, .user = &state};
  h2_gizclaw_track_t other = track;
  assert(h2_gizclaw_service_set_track(service, &track) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(service, &other) ==
         H2_PAL_ERR_INVALID_STATE);
  assert(h2_gizclaw_service_unset_track(service, &other) ==
         H2_PAL_ERR_INVALID_STATE);
  uint8_t pcm[4];
  size_t len;
  const size_t invalid_lengths[] = {0u, 1u, 3u, 5u, SIZE_MAX};
  for (size_t i = 0; i < sizeof(invalid_lengths) / sizeof(invalid_lengths[0]);
       ++i) {
    state.len = invalid_lengths[i];
    len = 99u;
    assert(h2_gizclaw_service_pcm_read_internal(service, pcm, sizeof(pcm),
                                                &len) == H2_PAL_ERR_FORMAT);
    assert(len == 0u);
  }
  state.len = 4u;
  state.result = H2_PAL_ERR_WOULD_BLOCK;
  assert(h2_gizclaw_service_pcm_read_internal(service, pcm, sizeof(pcm),
                                              &len) == H2_PAL_ERR_WOULD_BLOCK);
  assert(len == 0u);
  state.result = H2_PAL_ERR_IO;
  assert(h2_gizclaw_service_pcm_read_internal(service, pcm, sizeof(pcm),
                                              &len) == H2_PAL_ERR_IO);
  assert(len == 0u);
  state.result = H2_PAL_OK;
  assert(h2_gizclaw_service_pcm_read_internal(service, pcm, sizeof(pcm),
                                              &len) == H2_PAL_OK);
  assert(len == 4u);
  assert(h2_gizclaw_service_pcm_write_internal(service, pcm, sizeof(pcm)) ==
         H2_PAL_ERR_UNSUPPORTED);
  assert(h2_gizclaw_service_unset_track(service, &track) == H2_PAL_OK);
  assert(!h2_gizclaw_service_pcm_readable_internal(service));
  assert(h2_gizclaw_service_set_track(service, &other) == H2_PAL_OK);
  assert(h2_gizclaw_service_pcm_readable_internal(service));
  assert(h2_gizclaw_service_unset_track(service, &other) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

typedef struct speech_wire_test {
  h2_gizclaw_service_t* service;
  pthread_t app_thread;
  pthread_t network_thread;
  bool network_thread_set;
  bool real_client;
  bool extract;
  bool hold_after_first_write;
  unsigned mode;
  h2_gizclaw_rpc_stream_fn receive;
  void* receive_user;
  h2_atomic_uint_t starts;
  h2_atomic_uint_t captures;
  h2_atomic_uint_t captured_bytes;
  h2_atomic_uint_t uploaded_bytes;
  h2_atomic_uint_t destroys;
  h2_atomic_uint_t callbacks;
  h2_atomic_uint_t pacing_warnings;
  h2_atomic_bool_t pause_write;
  h2_atomic_bool_t audio_started;
  unsigned writes;
  unsigned finishes;
  bool finished;
  unsigned response_stage;
  size_t capture_total;
  size_t bytes_len;
  uint8_t bytes[24000];
} speech_wire_test_t;

static void speech_wire_test_atomics_init(speech_wire_test_t* value) {
  assert(h2_atomic_uint_init(&value->starts, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->captures, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->captured_bytes, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->uploaded_bytes, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->destroys, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->callbacks, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->pacing_warnings, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->pause_write, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->audio_started, 0) == H2_ATOMIC_OK);
}

static speech_wire_test_t* s_speech;

static int speech_test_start(h2_gizclaw_client_t* client,
                             h2_gizclaw_rpc_method_t method,
                             h2_gizclaw_rpc_bytes_t payload, uint32_t timeout,
                             h2_gizclaw_rpc_stream_fn receive, void* user,
                             h2_gizclaw_rpc_request_t** out) {
  speech_wire_test_t* test = s_speech;
  assert(client == (test->real_client ? test->service->client
                                      : (h2_gizclaw_client_t*)s_env));
  assert(!pthread_equal(pthread_self(), test->app_thread));
  test->network_thread = pthread_self();
  test->network_thread_set = true;
  assert(timeout > 0u && timeout <= 2000u);
  assert(method == (test->extract ? H2_GIZCLAW_RPC_SERVER_SPEECH_EXTRACT
                                  : H2_GIZCLAW_RPC_SERVER_SPEECH_TRANSCRIBE));
  pb_istream_t stream = pb_istream_from_buffer(payload.data, payload.len);
  if (test->extract) {
    gizclaw_rpc_v1_SpeechExtractRequest* message = h2_pal_mem_alloc(
        h2_desktop_platform_default_allocator(), sizeof(*message));
    assert(message != NULL);
    memset(message, 0, sizeof(*message));
    assert(pb_decode(&stream, gizclaw_rpc_v1_SpeechExtractRequest_fields,
                     message));
    assert(strcmp(message->asr_model_name, "asr") == 0 &&
           strcmp(message->schema_json, "{}") == 0);
    h2_pal_mem_free(h2_desktop_platform_default_allocator(), message);
  } else {
    gizclaw_rpc_v1_SpeechTranscribeRequest message =
        gizclaw_rpc_v1_SpeechTranscribeRequest_init_zero;
    assert(pb_decode(&stream, gizclaw_rpc_v1_SpeechTranscribeRequest_fields,
                     &message));
    assert(strcmp(message.model_name, "asr") == 0);
  }
  *out = NULL;
  unsigned starts = h2_atomic_fetch_add(&test->starts, 1u) + 1u;
  if (starts <= 2u) return H2_PAL_ERR_WOULD_BLOCK;
  test->receive = receive;
  test->receive_user = user;
  *out = (h2_gizclaw_rpc_request_t*)test;
  return H2_PAL_OK;
}

static int speech_test_write(h2_gizclaw_rpc_request_t* request,
                             const uint8_t* data, size_t len) {
  speech_wire_test_t* test = (speech_wire_test_t*)request;
  assert(pthread_equal(pthread_self(), test->network_thread));
  assert(!test->finished && len != 0u && len <= 640u);
  ++test->writes;
  if (h2_atomic_load(&test->pause_write) || test->writes <= 2u)
    return H2_PAL_ERR_WOULD_BLOCK;
  assert(len <= sizeof(test->bytes) - test->bytes_len);
  memcpy(test->bytes + test->bytes_len, data, len);
  test->bytes_len += len;
  h2_atomic_store_explicit(&test->uploaded_bytes, (unsigned)test->bytes_len,
                           H2_ATOMIC_RELEASE);
  /* Hold the next frame after one real local admission in the readiness test.
   */
  if (test->hold_after_first_write && test->bytes_len == len)
    h2_atomic_store(&test->pause_write, true);
  return H2_PAL_OK;
}

static int speech_test_finish(h2_gizclaw_rpc_request_t* request) {
  speech_wire_test_t* test = (speech_wire_test_t*)request;
  assert(pthread_equal(pthread_self(), test->network_thread));
  assert(test->bytes_len == h2_atomic_load(&test->captured_bytes));
  assert(!test->finished);
  if (++test->finishes <= 2u) return H2_PAL_ERR_WOULD_BLOCK;
  test->finished = true;
  return H2_PAL_OK;
}

static int speech_test_result(h2_gizclaw_rpc_request_t* request,
                              h2_gizclaw_rpc_response_t* out) {
  speech_wire_test_t* test = (speech_wire_test_t*)request;
  assert(pthread_equal(pthread_self(), test->network_thread));
  memset(out, 0, sizeof(*out));
  /* A real server answers a Speech request only once it has seen input, and a
   * caller that has not opened the microphone yet still owns the audio route.
   * Without this gate the network task can settle the request between do and
   * audio_start, detaching the route under the caller. */
  if (!h2_atomic_load(&test->audio_started)) return H2_PAL_ERR_WOULD_BLOCK;
  if (test->mode == 17u || test->mode == 18u) {
    if (h2_atomic_load(&test->captures) < 2u ||
        test->response_stage >= (test->mode == 17u ? 1u : 2u))
      return H2_PAL_ERR_WOULD_BLOCK;
    h2_gizclaw_rpc_stream_event_t event = {
        .kind = test->response_stage++ == 0u ? H2_GIZCLAW_RPC_STREAM_RESPONSE
                                             : H2_GIZCLAW_RPC_STREAM_EOS,
        .has_error = test->mode == 17u};
    int rc = test->receive(test->receive_user, &event);
    return rc == H2_PAL_OK ? H2_PAL_ERR_WOULD_BLOCK : rc;
  }
  if (test->mode == 6u) {
    h2_gizclaw_rpc_stream_event_t event = {
        .kind = H2_GIZCLAW_RPC_STREAM_RESPONSE, .has_error = true};
    return test->receive(test->receive_user, &event);
  }
  if (!test->finished) return H2_PAL_ERR_WOULD_BLOCK;
  if (test->response_stage < (test->mode == 9u ? 1u : 2u)) {
    h2_gizclaw_rpc_stream_event_t event = {
        .kind = test->response_stage++ == 0u ? H2_GIZCLAW_RPC_STREAM_RESPONSE
                                             : H2_GIZCLAW_RPC_STREAM_EOS};
    int rc = test->receive(test->receive_user, &event);
    return rc == H2_PAL_OK ? H2_PAL_ERR_WOULD_BLOCK : rc;
  }
  static const uint8_t transcribe[] = {0x0a, 5, 'h', 'e', 'l', 'l', 'o'};
  static const uint8_t extract[] = {0x0a, 5,   'h', 'e', 'l', 'l', 'o',
                                    0x12, 11,  '{', '"', 'v', 'a', 'l',
                                    'u',  'e', '"', ':', '7', '}'};
  static const uint8_t malformed[] = {0x0a, 10, 'x'};
  static const uint8_t invalid_utf8[] = {0x0a, 1, 0xff};
  const uint8_t* bytes = test->extract ? extract : transcribe;
  size_t len = test->extract ? sizeof(extract) : sizeof(transcribe);
  if (test->mode == 7u) {
    bytes = malformed;
    len = sizeof(malformed);
  }
  if (test->mode == 8u) {
    bytes = invalid_utf8;
    len = sizeof(invalid_utf8);
  }
  out->result_payload =
      h2_pal_mem_alloc(h2_desktop_platform_default_allocator(), len);
  assert(out->result_payload != NULL);
  memcpy(out->result_payload, bytes, len);
  out->result_payload_len = len;
  return H2_PAL_OK;
}

static void speech_test_cancel(h2_gizclaw_rpc_request_t* request) {
  assert(request == (h2_gizclaw_rpc_request_t*)s_speech);
  assert(pthread_equal(pthread_self(), s_speech->network_thread));
}
static void speech_test_destroy(h2_gizclaw_rpc_request_t* request) {
  assert(request == (h2_gizclaw_rpc_request_t*)s_speech);
  assert(pthread_equal(pthread_self(), s_speech->network_thread));
  h2_atomic_fetch_add(&s_speech->destroys, 1u);
}
static const h2_gizclaw_async_rpc_ops_t speech_test_ops = {
    .start_stream = speech_test_start,
    .write = speech_test_write,
    .finish_write = speech_test_finish,
    .result = speech_test_result,
    .cancel = speech_test_cancel,
    .destroy = speech_test_destroy};

static h2_pal_result_t speech_test_capture(void* user, uint8_t* pcm,
                                           size_t capacity, size_t* out_len) {
  speech_wire_test_t* test = user;
  assert(!pthread_equal(pthread_self(), test->app_thread));
  /* The published route enables reads only after the network task starts RPC.
   */
  assert(test->network_thread_set &&
         !pthread_equal(pthread_self(), test->network_thread));
  if (test->mode == 3u) return H2_PAL_ERR_IO;
  unsigned offset = h2_atomic_load(&test->captured_bytes);
  if (offset >= test->capture_total) return H2_PAL_ERR_WOULD_BLOCK;
  if (test->mode == 16u)
    assert(h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 30u) ==
           H2_PAL_OK);
  size_t len = test->capture_total - offset;
  if (len > capacity) len = capacity;
  for (size_t i = 0u; i < len; ++i) pcm[i] = (uint8_t)(offset + i);
  *out_len = len;
  h2_atomic_store(&test->captured_bytes, offset + (unsigned)len);
  h2_atomic_fetch_add(&test->captures, 1u);
  return H2_PAL_OK;
}
/* Opening the microphone also releases the scripted server: see the gate in
 * speech_test_result. */
static h2_pal_result_t speech_audio_start(speech_wire_test_t* test) {
  const h2_pal_result_t rc = h2_gizclaw_service_audio_start(test->service);
  if (rc == H2_PAL_OK) h2_atomic_store(&test->audio_started, true);
  return rc;
}

static void assert_conversation_route_conflict(h2_gizclaw_service_t* service) {
  const h2_pal_sync_api_t* sync = service->config.sync;
  assert(h2_gizclaw_service_pcm_readable_internal(service));
  assert(h2_pal_mutex_lock(sync, service->mutex) == H2_PAL_OK);
  void* speech = h2_atomic_load(&service->speech_request);
  void* play = service->audio_play;
  assert(speech != NULL || play != NULL);
  assert(h2_atomic_load(&service->media_request) == NULL);
  assert(h2_pal_mutex_unlock(sync, service->mutex) == H2_PAL_OK);
  h2_gizclaw_conversation_t* conversation = NULL;
  assert(h2_gizclaw_conversation_create(service, (h2_gizclaw_str_t){"test", 4},
                                        NULL, NULL, NULL,
                                        &conversation) == H2_PAL_OK);
  for (unsigned attempt = 0; attempt < 2; ++attempt) {
    assert(h2_gizclaw_service_audio_start(service) == H2_PAL_ERR_INVALID_STATE);
    assert(h2_gizclaw_conversation_cancel(conversation) == H2_PAL_OK);
    assert(h2_pal_mutex_lock(sync, service->mutex) == H2_PAL_OK);
    assert(h2_atomic_load(&service->speech_request) == speech);
    assert(service->audio_play == play);
    assert(h2_atomic_load(&service->media_request) == NULL);
    assert(h2_pal_mutex_unlock(sync, service->mutex) == H2_PAL_OK);
  }
  h2_gizclaw_conversation_release(conversation);
}

static h2_pal_result_t speech_running_clock(void* user, uint64_t* out) {
  test_env_t* env = user;
  h2_pal_result_t rc =
      h2_pal_time_get_monotonic_ms(h2_desktop_platform_time_api(), out);
  if (rc == H2_PAL_OK) *out += h2_atomic_load(&env->clock_ms);
  return rc;
}

static int speech_pacing_log(void* user, h2_pal_log_level_t level,
                             const char* scope, const char* message) {
  speech_wire_test_t* test = user;
  if (strstr(message, "stage=uplink_cycle_overrun") != NULL) {
    assert(level == H2_PAL_LOG_WARN && strcmp(scope, "gizclaw") == 0);
    unsigned long long elapsed = 0, overrun = 0;
    assert(sscanf(message,
                  "stage=uplink_cycle_overrun elapsed_ms=%llu overrun_ms=%llu",
                  &elapsed, &overrun) == 2);
    assert(elapsed > 20u && overrun == elapsed - 20u);
    h2_atomic_fetch_add(&test->pacing_warnings, 1u);
  }
  return H2_PAL_OK;
}

static void detached_speech_complete(
    void* user, h2_gizclaw_req_t* request,
    const h2_gizclaw_operation_result_t* result) {
  speech_wire_test_t* wire = user;
  assert(request != NULL);
  assert(result->result ==
         (wire->mode == 6u ? H2_GIZCLAW_ERR_REMOTE : H2_PAL_ERR_CLOSED));
  h2_atomic_fetch_add(&wire->callbacks, 1u);
}

static void test_speech_detach_releases_legacy_window(void) {
  for (unsigned failure = 0u; failure < 2u; ++failure) {
    for (unsigned queued_callback = 0u; queued_callback < 2u;
         ++queued_callback) {
      test_env_t env;
      h2_gizclaw_service_t* service = create_service(&env, 4u);
      h2_atomic_store(&env.event_emitted, true);
      h2_gizclaw_track_t* track = NULL;
      const h2_gizclaw_pcm_track_config_t config = {
          .allocator = service->client_config.allocator,
          .sync = service->config.sync};
      assert(h2_gizclaw_pcm_track_create(&config, &track) == H2_PAL_OK);
      assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
      assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
      h2_gizclaw_async_rpc_test_set_ops(&speech_test_ops);
      const h2_gizclaw_speech_transcribe_options_t options = {
          .model_name = {"asr", 3u}, .content_type = {"audio/pcm", 9u}};
      speech_wire_test_t first = {.service = service,
                                  .app_thread = pthread_self(),
                                  .mode = failure ? 6u : 0u};
      speech_wire_test_atomics_init(&first);
      s_speech = &first;
      h2_gizclaw_req_t* previous = NULL;
      assert(h2_gizclaw_req_create_speech_transcribe(
                 service, 10001u, &options, 2000u, &previous) == H2_PAL_OK);
      assert(h2_gizclaw_req_do(previous, &first, NULL, NULL,
                               queued_callback ? detached_speech_complete
                                               : NULL) == H2_PAL_OK);
      assert(speech_audio_start(&first) == H2_PAL_OK);
      wait_for_count(&first.starts, 3u);
      if (!failure) assert(h2_gizclaw_req_cancel(previous) == H2_PAL_OK);
      assert(h2_gizclaw_req_wait(previous, 3000u) ==
             (failure ? H2_GIZCLAW_ERR_REMOTE : H2_PAL_ERR_CLOSED));
      assert(h2_atomic_load(&first.destroys) == 1u);
      assert(h2_atomic_load(&first.callbacks) == 0u);
      if (queued_callback) {
        h2_gizclaw_req_release(previous);
        previous = NULL; /* Only undispatched completion retains its owner. */
      }

      /* No END was sent. A retained handle or pending callback must not retain
       * PCM ownership once terminal detach has drained its worker references.
       */
      speech_wire_test_t second = {.service = service,
                                   .app_thread = pthread_self()};
      speech_wire_test_atomics_init(&second);
      s_speech = &second;
      h2_gizclaw_req_t* next = NULL;
      assert(h2_gizclaw_req_create_speech_transcribe(
                 service, 10002u, &options, 2000u, &next) == H2_PAL_OK);
      assert(h2_gizclaw_req_do(next, NULL, NULL, NULL, NULL) == H2_PAL_OK);
      assert(speech_audio_start(&second) == H2_PAL_OK);
      assert(h2_atomic_load(&first.callbacks) == 0u);
      assert(h2_gizclaw_req_cancel(next) == H2_PAL_OK);
      assert(h2_gizclaw_req_wait(next, 3000u) == H2_PAL_ERR_CLOSED);
      h2_gizclaw_req_release(next);
      if (previous != NULL) h2_gizclaw_req_release(previous);
      assert(h2_gizclaw_service_poll(service, 32u, NULL) == H2_PAL_OK);
      assert(h2_atomic_load(&first.callbacks) == queued_callback);
      assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_OK);
      assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
      assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
      assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
      h2_gizclaw_async_rpc_test_set_ops(NULL);
      s_speech = NULL;
    }
  }
}

typedef struct speech_lock_failure {
  h2_gizclaw_service_t* service;
  const h2_pal_sync_api_t* original;
  h2_pal_mutex_t* audio_mutex;
  h2_pal_mutex_t* input_mutex;
  unsigned fail_stage; /* audio, input, or Service mutex during retirement. */
  h2_atomic_bool_t fail_audio;
  h2_atomic_uint_t failures;
  pthread_mutex_t gate;
  pthread_cond_t progress;
  bool snapshot_entered, resume_snapshot;
  h2_pal_result_t snapshot_result;
  h2_gizclaw_audio_input_state_t snapshot;
} speech_lock_failure_t;
static speech_lock_failure_t* s_speech_lock_failure;
static _Thread_local bool speech_snapshot_task;
static _Thread_local bool speech_fault_audio_owned;

static h2_pal_result_t speech_fault_create_mutex(
    void* user, const h2_pal_mutex_config_t* config, h2_pal_mutex_t** out) {
  speech_lock_failure_t* fault = s_speech_lock_failure;
  h2_pal_result_t rc = fault->original->vtable->create_mutex(user, config, out);
  if (rc == H2_PAL_OK && config->name != NULL &&
      strcmp(config->name, "$gizclaw/speech-input") == 0)
    fault->input_mutex = *out;
  return rc;
}
static h2_pal_result_t speech_fault_lock_mutex(void* user,
                                               h2_pal_mutex_t* mutex) {
  speech_lock_failure_t* fault = s_speech_lock_failure;
  const bool fail =
      fault->fail_stage == 0u
          ? mutex == fault->audio_mutex
          : speech_fault_audio_owned &&
                mutex == (fault->fail_stage == 1u ? fault->input_mutex
                                                  : fault->service->mutex);
  if (fail && h2_atomic_load(&fault->fail_audio)) {
    h2_atomic_fetch_add(&fault->failures, 1u);
    return H2_PAL_ERR_IO;
  }
  if (speech_snapshot_task && mutex == fault->input_mutex) {
    assert(pthread_mutex_lock(&fault->gate) == 0);
    fault->snapshot_entered = true;
    assert(pthread_cond_broadcast(&fault->progress) == 0);
    while (!fault->resume_snapshot)
      assert(pthread_cond_wait(&fault->progress, &fault->gate) == 0);
    assert(pthread_mutex_unlock(&fault->gate) == 0);
  }
  h2_pal_result_t rc = fault->original->vtable->lock_mutex(user, mutex);
  if (rc == H2_PAL_OK && mutex == fault->audio_mutex)
    speech_fault_audio_owned = true;
  return rc;
}
static h2_pal_result_t speech_fault_unlock_mutex(void* user,
                                                 h2_pal_mutex_t* mutex) {
  speech_lock_failure_t* fault = s_speech_lock_failure;
  h2_pal_result_t rc = fault->original->vtable->unlock_mutex(user, mutex);
  if (rc == H2_PAL_OK && mutex == fault->audio_mutex)
    speech_fault_audio_owned = false;
  return rc;
}
static void* speech_snapshot_entry(void* user) {
  speech_lock_failure_t* fault = user;
  speech_snapshot_task = true;
  fault->snapshot_result =
      h2_gizclaw_service_audio_input_snapshot(fault->service, &fault->snapshot);
  speech_snapshot_task = false;
  return NULL;
}

static void test_speech_retirement_retries_audio_lock(void) {
  for (unsigned stop_before_recovery = 0u; stop_before_recovery < 2u;
       ++stop_before_recovery) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_service(&env, 4u);
    h2_atomic_store(&env.event_emitted, true);
    service->client_config.time = h2_desktop_platform_time_api();
    speech_lock_failure_t fault = {.service = service,
                                   .original = service->config.sync,
                                   .audio_mutex = service->audio_mutex};
    assert(h2_atomic_bool_init(&fault.fail_audio, false) == H2_ATOMIC_OK);
    assert(h2_atomic_uint_init(&fault.failures, 0u) == H2_ATOMIC_OK);
    assert(pthread_mutex_init(&fault.gate, NULL) == 0);
    assert(pthread_cond_init(&fault.progress, NULL) == 0);
    h2_pal_sync_vtable_t sync_vtable = *fault.original->vtable;
    sync_vtable.create_mutex = speech_fault_create_mutex;
    sync_vtable.lock_mutex = speech_fault_lock_mutex;
    sync_vtable.unlock_mutex = speech_fault_unlock_mutex;
    const h2_pal_sync_api_t sync = {.user = fault.original->user,
                                    .vtable = &sync_vtable};
    s_speech_lock_failure = &fault;
    service->config.sync = &sync;
    h2_gizclaw_track_t* track = NULL;
    const h2_gizclaw_pcm_track_config_t config = {
        .allocator = service->client_config.allocator, .sync = &sync};
    assert(h2_gizclaw_pcm_track_create(&config, &track) == H2_PAL_OK);
    assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    h2_gizclaw_async_rpc_test_set_ops(&speech_test_ops);
    speech_wire_test_t wire = {.service = service,
                               .app_thread = pthread_self()};
    speech_wire_test_atomics_init(&wire);
    s_speech = &wire;
    const h2_gizclaw_speech_transcribe_options_t options = {
        .model_name = {"asr", 3u}, .content_type = {"audio/pcm", 9u}};
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_speech_transcribe(
               service, 11001u, &options, 2000u, &request) == H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(speech_audio_start(&wire) == H2_PAL_OK);
    const uint8_t pcm[2] = {1, 2};
    assert(h2_gizclaw_pcm_track_write(track, pcm, sizeof(pcm)) == H2_PAL_OK);
    wait_for_count(&wire.starts, 3u);
    pthread_t snapshot;
    assert(pthread_create(&snapshot, NULL, speech_snapshot_entry, &fault) == 0);
    assert(pthread_mutex_lock(&fault.gate) == 0);
    while (!fault.snapshot_entered)
      assert(pthread_cond_wait(&fault.progress, &fault.gate) == 0);
    assert(pthread_mutex_unlock(&fault.gate) == 0);

    /* Snapshot already owns audio_mutex and is about to use input. A failed
     * stop lock must preserve both input and request, even after caller
     * release. */
    h2_atomic_store(&fault.fail_audio, true);
    assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 3000u) == H2_PAL_ERR_CLOSED);
    assert(h2_atomic_load(&fault.failures) != 0u);
    h2_gizclaw_pcm_capture_id_t id;
    assert(h2_gizclaw_pcm_capture_begin(track, &id) == H2_PAL_ERR_BUSY);
    h2_gizclaw_req_release(request);
    if (stop_before_recovery) {
      assert(h2_gizclaw_service_stop(service) == H2_PAL_ERR_IO);
      assert(!service->stopped);
    }
    assert(h2_pal_mutex_lock(&sync, service->mutex) == H2_PAL_OK);
    assert(h2_atomic_load(&service->speech_request) != NULL &&
           service->request_reference_count != 0u);
    assert(h2_pal_mutex_unlock(&sync, service->mutex) == H2_PAL_OK);
    assert(pthread_mutex_lock(&fault.gate) == 0);
    fault.resume_snapshot = true;
    assert(pthread_cond_broadcast(&fault.progress) == 0);
    assert(pthread_mutex_unlock(&fault.gate) == 0);
    assert(pthread_join(snapshot, NULL) == 0);
    assert(fault.snapshot_result == H2_PAL_OK && !fault.snapshot.active &&
           !fault.snapshot.ready);
    assert(h2_gizclaw_pcm_capture_begin(track, &id) == H2_PAL_ERR_BUSY);

    h2_atomic_store(&fault.fail_audio, false);
    if (stop_before_recovery)
      assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    size_t references = 1u;
    for (unsigned spins = 0u; spins < 3000u && references != 0u; ++spins) {
      assert(h2_pal_mutex_lock(&sync, service->mutex) == H2_PAL_OK);
      references = service->request_reference_count;
      assert(h2_pal_mutex_unlock(&sync, service->mutex) == H2_PAL_OK);
      if (references != 0u)
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
    }
    assert(references == 0u);
    assert(h2_gizclaw_pcm_capture_begin(track, &id) == H2_PAL_OK);
    assert(h2_gizclaw_pcm_capture_discard(track, id) == H2_PAL_OK);
    assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_OK);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
    s_speech_lock_failure = NULL;
    s_speech = NULL;
    h2_gizclaw_async_rpc_test_set_ops(NULL);
    assert(pthread_cond_destroy(&fault.progress) == 0);
    assert(pthread_mutex_destroy(&fault.gate) == 0);
    h2_atomic_uint_destroy(&fault.failures);
    h2_atomic_bool_destroy(&fault.fail_audio);
  }
}

static void test_speech_retirement_retries_inner_locks(void) {
  for (unsigned stage = 1u; stage <= 2u; ++stage) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_service(&env, 4u);
    h2_atomic_store(&env.event_emitted, true);
    speech_lock_failure_t fault = {.service = service,
                                   .original = service->config.sync,
                                   .audio_mutex = service->audio_mutex,
                                   .fail_stage = stage};
    assert(h2_atomic_bool_init(&fault.fail_audio, false) == H2_ATOMIC_OK);
    assert(h2_atomic_uint_init(&fault.failures, 0u) == H2_ATOMIC_OK);
    h2_pal_sync_vtable_t sync_vtable = *fault.original->vtable;
    sync_vtable.create_mutex = speech_fault_create_mutex;
    sync_vtable.lock_mutex = speech_fault_lock_mutex;
    sync_vtable.unlock_mutex = speech_fault_unlock_mutex;
    const h2_pal_sync_api_t sync = {.user = fault.original->user,
                                    .vtable = &sync_vtable};
    s_speech_lock_failure = &fault;
    service->config.sync = &sync;
    h2_gizclaw_track_t* track = NULL;
    const h2_gizclaw_pcm_track_config_t config = {
        .allocator = service->client_config.allocator, .sync = &sync};
    assert(h2_gizclaw_pcm_track_create(&config, &track) == H2_PAL_OK);
    assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
    speech_wire_test_t wire = {.service = service,
                               .app_thread = pthread_self()};
    speech_wire_test_atomics_init(&wire);
    s_speech = &wire;
    h2_gizclaw_async_rpc_test_set_ops(&speech_test_ops);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    const h2_gizclaw_speech_transcribe_options_t options = {
        .model_name = {"asr", 3u}, .content_type = {"audio/pcm", 9u}};
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_speech_transcribe(service, 11010u + stage,
                                                   &options, 2000u,
                                                   &request) == H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(speech_audio_start(&wire) == H2_PAL_OK);
    const uint8_t pcm[640] = {0};
    assert(h2_gizclaw_pcm_track_write(track, pcm, sizeof(pcm)) == H2_PAL_OK);
    wait_for_count(&wire.uploaded_bytes, sizeof(pcm));
    /* Only fail the nested retirement acquisition while audio_mutex is held;
     * ordinary Service/request locks and worker input accesses still succeed.
     */
    h2_atomic_store(&fault.fail_audio, true);
    assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_ERR_CLOSED);
    wait_for_count(&fault.failures, 1u);
    h2_gizclaw_req_release(request);
    assert(h2_atomic_load(&service->speech_request) != NULL);
    h2_gizclaw_pcm_capture_id_t id = 0u;
    assert(h2_gizclaw_pcm_capture_begin(track, &id) == H2_PAL_ERR_BUSY);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_ERR_IO);
    assert(!service->stopped &&
           h2_atomic_load(&service->speech_request) != NULL &&
           service->request_reference_count != 0u);
    h2_atomic_store(&fault.fail_audio, false);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_atomic_load(&service->speech_request) == NULL &&
           service->request_reference_count == 0u);
    assert(h2_gizclaw_pcm_capture_begin(track, &id) == H2_PAL_OK);
    assert(h2_gizclaw_pcm_capture_discard(track, id) == H2_PAL_OK);
    assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
    h2_gizclaw_async_rpc_test_set_ops(NULL);
    s_speech = NULL;
    s_speech_lock_failure = NULL;
    h2_atomic_uint_destroy(&fault.failures);
    h2_atomic_bool_destroy(&fault.fail_audio);
  }
}

typedef struct speech_admission_gate {
  h2_gizclaw_service_t* service;
  h2_gizclaw_req_t* request;
  const h2_pal_sync_api_t* original;
  h2_pal_mutex_t* audio_mutex;
  pthread_mutex_t gate;
  pthread_cond_t progress;
  bool entered, resume;
  unsigned attempts;
  h2_pal_result_t result;
} speech_admission_gate_t;
static speech_admission_gate_t* s_speech_admission_gate;
static _Thread_local bool speech_admission_task;

static h2_pal_result_t speech_admission_lock(void* user,
                                             h2_pal_mutex_t* mutex) {
  speech_admission_gate_t* gate = s_speech_admission_gate;
  if (speech_admission_task && mutex == gate->audio_mutex) {
    /* First lock is admission after req_do's initial service-state check.
     * A later cleanup attempt would fail, reproducing the stranded-route case.
     */
    if (gate->attempts++ != 0u) return H2_PAL_ERR_IO;
    assert(pthread_mutex_lock(&gate->gate) == 0);
    gate->entered = true;
    assert(pthread_cond_broadcast(&gate->progress) == 0);
    while (!gate->resume)
      assert(pthread_cond_wait(&gate->progress, &gate->gate) == 0);
    assert(pthread_mutex_unlock(&gate->gate) == 0);
  }
  return gate->original->vtable->lock_mutex(user, mutex);
}
static void* speech_admission_entry(void* user) {
  speech_admission_gate_t* gate = user;
  speech_admission_task = true;
  gate->result = h2_gizclaw_req_do(gate->request, NULL, NULL, NULL, NULL);
  speech_admission_task = false;
  return NULL;
}

static void test_speech_admission_after_stop(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 4u);
  h2_atomic_store(&env.event_emitted, true);
  speech_admission_gate_t gate = {.service = service,
                                  .original = service->config.sync,
                                  .audio_mutex = service->audio_mutex};
  assert(pthread_mutex_init(&gate.gate, NULL) == 0);
  assert(pthread_cond_init(&gate.progress, NULL) == 0);
  h2_pal_sync_vtable_t sync_vtable = *gate.original->vtable;
  sync_vtable.lock_mutex = speech_admission_lock;
  const h2_pal_sync_api_t sync = {.user = gate.original->user,
                                  .vtable = &sync_vtable};
  s_speech_admission_gate = &gate;
  service->config.sync = &sync;
  h2_gizclaw_track_t* track = NULL;
  const h2_gizclaw_pcm_track_config_t config = {
      .allocator = service->client_config.allocator, .sync = &sync};
  assert(h2_gizclaw_pcm_track_create(&config, &track) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  const h2_gizclaw_speech_transcribe_options_t options = {
      .model_name = {"asr", 3u}, .content_type = {"audio/pcm", 9u}};
  assert(h2_gizclaw_req_create_speech_transcribe(
             service, 12001u, &options, 2000u, &gate.request) == H2_PAL_OK);
  pthread_t admission;
  assert(pthread_create(&admission, NULL, speech_admission_entry, &gate) == 0);
  assert(pthread_mutex_lock(&gate.gate) == 0);
  while (!gate.entered)
    assert(pthread_cond_wait(&gate.progress, &gate.gate) == 0);
  assert(pthread_mutex_unlock(&gate.gate) == 0);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK && service->stopped);
  assert(pthread_mutex_lock(&gate.gate) == 0);
  gate.resume = true;
  assert(pthread_cond_broadcast(&gate.progress) == 0);
  assert(pthread_mutex_unlock(&gate.gate) == 0);
  assert(pthread_join(admission, NULL) == 0);
  assert(gate.result == H2_PAL_ERR_CLOSED && gate.attempts == 1u);
  assert(h2_atomic_load(&service->speech_request) == NULL);
  h2_gizclaw_req_release(gate.request);
  assert(service->request_reference_count == 0u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
  s_speech_admission_gate = NULL;
  assert(pthread_cond_destroy(&gate.progress) == 0);
  assert(pthread_mutex_destroy(&gate.gate) == 0);
}

static void test_speech_managed_requests(void) {
  for (unsigned mode = 0u; mode < 19u; ++mode) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_service(&env, 4u);
    h2_atomic_store(&env.event_emitted, true);
    /* Audio now runs on real 20 ms deadlines; retain an offset to inject the
     * timeout case without freezing the audio worker's clock. */
    static const h2_pal_time_vtable_t tv = {
        .get_monotonic_ms = speech_running_clock,
        .get_wall_ms = fake_valid_wall,
        .get_wall_status = fake_valid_wall_status};
    h2_pal_time_api_t time = {.user = &env, .vtable = &tv};
    service->client_config.time = &time;
    speech_wire_test_t test = {.service = service,
                               .app_thread = pthread_self(),
                               .extract = mode % 2u == 1u,
                               .hold_after_first_write = mode == 0u,
                               .mode = mode,
                               .capture_total = mode == 0u ? 24000u : 1280u};
    speech_wire_test_atomics_init(&test);
    h2_atomic_store(&test.pause_write, mode == 0u || mode == 2u || mode == 5u ||
                                           mode == 12u || mode == 14u ||
                                           mode == 15u || mode == 17u ||
                                           mode == 18u);
    s_speech = &test;
    static const h2_pal_log_vtable_t log_vtable = {.write = speech_pacing_log};
    const h2_pal_log_api_t log = {.user = &test, .vtable = &log_vtable};
    service->client_config.log = &log;
    h2_gizclaw_async_rpc_test_set_ops(&speech_test_ops);
    const h2_gizclaw_track_vtable_t track_vtable = {.read =
                                                        speech_test_capture};
    h2_gizclaw_track_t track = {.user = &test, .vtable = &track_vtable};
    if (mode != 4u)
      assert(h2_gizclaw_service_set_track(service, &track) == H2_PAL_OK);
    char model[] = "asr", schema[] = "{}";
    h2_gizclaw_speech_transcribe_options_t asr = {
        .model_name = {model, 3u}, .content_type = {"audio/pcm", 9u}};
    h2_gizclaw_speech_extract_options_t extract = {
        .asr_model_name = {model, 3u},
        .extract_model_name = {"llm", 3u},
        .content_type = {"audio/pcm", 9u},
        .schema_json = {schema, 2u}};
    h2_gizclaw_req_t* request = NULL;
    h2_pal_result_t rc = test.extract
                             ? h2_gizclaw_req_create_speech_extract(
                                   service, mode, &extract, 2000u, &request)
                             : h2_gizclaw_req_create_speech_transcribe(
                                   service, mode, &asr, 2000u, &request);
    assert(rc == H2_PAL_OK && h2_atomic_load(&test.starts) == 0u);
    model[0] = 'X';
    schema[0] = 'X';
    uint8_t storage_bytes[256];
    h2_gizclaw_resp_storage_t storage = {storage_bytes, sizeof(storage_bytes),
                                         0u};
    h2_gizclaw_speech_extract_response_t result = {0};
    h2_gizclaw_speech_transcribe_response_t transcript = {0};
    assert(h2_gizclaw_service_audio_end(service) == H2_PAL_ERR_INVALID_STATE);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) ==
           H2_PAL_ERR_INVALID_STATE);
    if (mode == 13u) h2_atomic_store(&env.connect_gate, false);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    if (mode == 4u) {
      assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) ==
             H2_PAL_ERR_INVALID_STATE);
      h2_gizclaw_req_release(request);
      assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
      assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
      continue;
    }
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    h2_gizclaw_audio_input_state_t input_state;
    assert(h2_gizclaw_service_audio_input_snapshot(service, &input_state) ==
           H2_PAL_OK);
    assert(!input_state.active && !input_state.ready);
    assert(speech_audio_start(&test) == H2_PAL_OK);
    if (mode == 13u) {
      assert(h2_gizclaw_service_audio_input_snapshot(service, &input_state) ==
             H2_PAL_OK);
      assert(input_state.generation == 1u && input_state.active &&
             !input_state.ready);
      assert(input_state.route == H2_GIZCLAW_AUDIO_INPUT_SPEECH);
    }
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) ==
           H2_PAL_ERR_INVALID_STATE);
    if (mode == 13u) {
      assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
      assert(h2_gizclaw_service_audio_input_snapshot(service, &input_state) ==
             H2_PAL_OK);
      assert(!input_state.active && !input_state.ready);
      h2_atomic_store(&env.connect_gate, true);
    }
    if (mode == 12u) {
      wait_for_count(&test.captures, 1u);
      h2_gizclaw_req_release(request);
      assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
      assert(h2_atomic_load(&test.destroys) == 1u);
      assert(h2_atomic_load(&service->speech_request) == NULL);
      assert(h2_gizclaw_service_unset_track(service, &track) == H2_PAL_OK);
      assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
      continue;
    }
    h2_pal_result_t expected = H2_PAL_OK;
    if (mode == 4u)
      expected = H2_PAL_ERR_INVALID_STATE;
    else if (mode == 3u)
      expected = H2_PAL_ERR_IO;
    else if (mode == 6u)
      expected = H2_GIZCLAW_ERR_REMOTE;
    else if (mode == 17u || mode == 18u) {
      /* A busy upload must not hide remote rejection or an invalid early EOS.
       * Neither case requires audio_end, and no input was accepted by wire. */
      expected = mode == 17u ? H2_GIZCLAW_ERR_REMOTE : H2_PAL_ERR_FORMAT;
      rc = h2_gizclaw_req_wait(request, 3000u);
      if (rc != expected)
        fprintf(stderr, "speech early mode=%u rc=%d expected=%d captures=%u\n",
                mode, rc, expected, h2_atomic_load(&test.captures));
      assert(rc == expected);
      assert(h2_atomic_load(&test.captures) == 2u);
      assert(h2_atomic_load(&test.uploaded_bytes) == 0u);
      assert(test.finishes == 0u);
    } else {
      wait_for_count(&test.starts, 3u);
      if (mode == 5u) {
        h2_atomic_store(&env.clock_ms, 2000u);
        expected = H2_PAL_ERR_TIMEOUT;
      } else if (mode == 2u) {
        wait_for_count(&test.captures, 1u);
        assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
        expected = H2_PAL_ERR_CLOSED;
      } else if (mode == 14u || mode == 15u) {
        wait_for_count(&test.captures, 1u);
        if (mode == 14u)
          assert(h2_gizclaw_service_unset_track(service, &track) == H2_PAL_OK);
        else
          assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
        expected = H2_PAL_ERR_CLOSED;
      } else {
        if (mode != 13u) {
          wait_for_count(&test.captures, 2u);
          if (mode == 0u) {
            /* One transport slot plus one retained PCM frame, no ASR ring.
             * A blocked write must not consume or overwrite more input. */
            struct timespec pause = {.tv_nsec = 100000000L};
            nanosleep(&pause, NULL);
            assert(h2_atomic_load(&test.captures) == 2u);
            assert(h2_atomic_load(&test.captured_bytes) == 1280u);
            assert(h2_atomic_load(&test.uploaded_bytes) == 0u);
            assert(h2_gizclaw_service_audio_input_snapshot(
                       service, &input_state) == H2_PAL_OK);
            assert(input_state.route == H2_GIZCLAW_AUDIO_INPUT_SPEECH);
            /* RPC open and bootstrap capture do not imply first PCM admission.
             */
            assert(input_state.active && !input_state.ready);
            h2_atomic_store(&test.pause_write, false);
            wait_for_count(&test.uploaded_bytes, 640u);
            uint64_t ready_started = 0u, ready_now = 0u;
            assert(h2_pal_time_get_monotonic_ms(h2_desktop_platform_time_api(),
                                                &ready_started) == H2_PAL_OK);
            do {
              assert(h2_gizclaw_service_audio_input_snapshot(
                         service, &input_state) == H2_PAL_OK);
              if (input_state.ready) break;
              assert(h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u) ==
                     H2_PAL_OK);
              assert(h2_pal_time_get_monotonic_ms(
                         h2_desktop_platform_time_api(), &ready_now) ==
                     H2_PAL_OK);
            } while (ready_now - ready_started < 5000u);
            assert(input_state.active && input_state.ready);
            /* The source can capture a third frame only after the network
             * owner published the first successful write and cleared its slot.
             */
            wait_for_count(&test.captures, 3u);
            assert(h2_atomic_load(&test.pause_write));
            nanosleep(&pause, NULL);
            assert(h2_atomic_load(&test.uploaded_bytes) == 640u);
            assert(h2_atomic_load(&test.captured_bytes) == 1920u);
            assert(h2_gizclaw_service_audio_input_snapshot(
                       service, &input_state) == H2_PAL_OK);
            /* Later writer WOULD_BLOCK does not revoke the one-shot barrier. */
            assert(input_state.active && input_state.ready);
          }
          assert(h2_gizclaw_req_wait(request, 0u) == H2_PAL_ERR_TIMEOUT);
        }
        if (mode <= 1u) assert_conversation_route_conflict(service);
        if (mode == 0u) {
          /* A second Speech request cannot steal the first one's Track route.
           */
          asr.model_name = (h2_gizclaw_str_t){"asr", 3u};
          h2_gizclaw_req_t* conflict = NULL;
          assert(h2_gizclaw_req_create_speech_transcribe(
                     service, 99u, &asr, 2000u, &conflict) == H2_PAL_OK);
          assert(h2_gizclaw_req_do(conflict, NULL, NULL, NULL, NULL) ==
                 H2_PAL_ERR_BUSY);
          h2_gizclaw_req_release(conflict);
        }
        assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
        if (mode == 0u) {
          assert(h2_gizclaw_service_audio_input_snapshot(
                     service, &input_state) == H2_PAL_OK);
          assert(!input_state.active && !input_state.ready);
        }
        unsigned accepted = h2_atomic_load(&test.captured_bytes);
        assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
        h2_atomic_store(&test.pause_write, false);
        if (mode == 9u) expected = H2_PAL_ERR_FORMAT;
        rc = h2_gizclaw_req_wait(request, 3000u);
        if (rc != expected)
          fprintf(stderr, "speech mode %u rc=%d expected=%d\n", mode, rc,
                  expected);
        assert(rc == expected);
        assert(h2_atomic_load(&test.captured_bytes) == accepted);
        if (mode == 13u) assert(accepted == 0u);
        assert(test.bytes_len == accepted && test.finishes == 3u);
        for (size_t i = 0u; i < test.bytes_len; ++i)
          assert(test.bytes[i] == (uint8_t)i);
      }
    }
    assert(h2_gizclaw_req_wait(request, 3000u) == expected);
    if (mode == 16u) wait_for_count(&test.pacing_warnings, 2u);
    assert(h2_atomic_load(&service->speech_request) == NULL);
    assert(h2_atomic_load(&test.callbacks) == 0u);
    if (mode != 4u) assert(h2_atomic_load(&test.destroys) == 1u);
    rc = test.extract
             ? h2_gizclaw_resp_parse_speech_extract(request, &storage, &result)
             : h2_gizclaw_resp_parse_speech_transcribe(request, &storage,
                                                       &transcript);
    h2_pal_result_t parse_expected =
        mode == 7u || mode == 8u ? H2_PAL_ERR_FORMAT : expected;
    assert(rc == parse_expected);
    if (parse_expected != H2_PAL_OK) {
      assert(result.transcript.len == 0u && transcript.transcript.len == 0u &&
             storage.used == 0u);
    } else {
      h2_gizclaw_str_t text =
          test.extract ? result.transcript : transcript.transcript;
      assert(text.len == 5u && memcmp(text.data, "hello", 5u) == 0);
      if (test.extract) assert(result.result_json.len == 11u);
      h2_gizclaw_resp_storage_t tiny = {storage_bytes, 1u, 0u};
      if (test.extract) {
        h2_gizclaw_speech_extract_response_t short_result;
        assert(h2_gizclaw_resp_parse_speech_extract(
                   request, &tiny, &short_result) == H2_PAL_ERR_NO_SPACE);
        assert(short_result.transcript.len == 0u && tiny.used == 0u);
      } else {
        assert(h2_gizclaw_resp_parse_speech_extract(
                   request, &storage, &result) == H2_PAL_ERR_INVALID_ARG);
      }
    }
    h2_gizclaw_req_release(request);
    if (mode == 14u) {
      /* Losing a Track closes this request, not the Service / Peer. */
      asr.model_name = (h2_gizclaw_str_t){"asr", 3u};
      h2_gizclaw_req_t* next = NULL;
      assert(h2_gizclaw_req_create_speech_transcribe(service, 100u, &asr, 2000u,
                                                     &next) == H2_PAL_OK);
      assert(h2_gizclaw_req_do(next, NULL, NULL, NULL, NULL) ==
             H2_PAL_ERR_INVALID_STATE);
      h2_gizclaw_req_release(next);
    }
    if (mode != 4u && mode != 14u)
      assert(h2_gizclaw_service_unset_track(service, &track) == H2_PAL_OK);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    rc = h2_gizclaw_service_deinit(service);
    if (rc != H2_PAL_OK)
      fprintf(stderr,
              "speech mode %u deinit=%d active=%zu refs=%zu caller=%zu "
              "pending=%d\n",
              mode, rc, service->active_count, service->request_reference_count,
              service->caller_reference_count, service->terminal_pending);
    assert(rc == H2_PAL_OK);
    if (parse_expected == H2_PAL_OK) {
      h2_gizclaw_str_t text =
          test.extract ? result.transcript : transcript.transcript;
      assert(memcmp(text.data, "hello", 5u) == 0);
    }
  }
  h2_gizclaw_async_rpc_test_set_ops(NULL);
}

static void test_speech_options_and_created_lifetime(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 1u);
  char schema[16386];
  memset(schema, ' ', sizeof(schema));
  schema[0] = '{';
  schema[1] = '}';
  h2_gizclaw_speech_extract_options_t options = {
      .asr_model_name = {"asr", 3u},
      .extract_model_name = {"llm", 3u},
      .content_type = {"audio/pcm", 9u},
      .schema_json = {schema, 16384u}};
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_speech_extract(service, 1u, &options, 1000u,
                                              &request) == H2_PAL_OK);
  uint8_t bytes[128];
  h2_gizclaw_resp_storage_t storage = {bytes, sizeof(bytes), 0u};
  h2_gizclaw_speech_extract_response_t out = {.transcript = {"dirty", 5u}};
  assert(h2_gizclaw_resp_parse_speech_extract(request, &storage, &out) ==
         H2_PAL_ERR_INVALID_STATE);
  assert(out.transcript.len == 0u && storage.used == 0u);
  assert(h2_gizclaw_req_wait(request, 0u) == H2_PAL_ERR_INVALID_STATE);
  h2_gizclaw_req_t* invalid = (h2_gizclaw_req_t*)1;
  options.schema_json.len = 16385u;
  assert(h2_gizclaw_req_create_speech_extract(service, 2u, &options, 1000u,
                                              &invalid) ==
             H2_PAL_ERR_INVALID_ARG &&
         invalid == NULL);
  options.schema_json.len = 2u;
  options.asr_model_name = (h2_gizclaw_str_t){"\xc0\x80", 2u};
  assert(h2_gizclaw_req_create_speech_extract(
             service, 2u, &options, 1000u, &invalid) == H2_PAL_ERR_INVALID_ARG);
  options.asr_model_name = (h2_gizclaw_str_t){"asr", 3u};
  assert(h2_gizclaw_req_create_speech_extract(
             service, 2u, &options, 0u, &invalid) == H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
  h2_gizclaw_req_release(request);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

typedef struct uplink_start_failure {
  unsigned starts, joins;
  bool downlink;
} uplink_start_failure_t;
static int failing_uplink_start(void* user,
                                const h2_pal_task_options_t* options,
                                h2_pal_task_entry_t entry, void* ctx,
                                h2_pal_task_t** out) {
  uplink_start_failure_t* test = user;
  ++test->starts;
  if (strcmp(options->name, test->downlink
                                ? h2_gizclaw_audio_downlink_task_name
                                : h2_gizclaw_audio_uplink_task_name) == 0) {
    *out = NULL;
    return H2_PAL_ERR_TASK;
  }
  return h2_pal_task_start(h2_desktop_platform_task_api(), options, entry, ctx,
                           out);
}
static int failing_uplink_join(void* user, h2_pal_task_t* task) {
  ++((uplink_start_failure_t*)user)->joins;
  return h2_pal_task_join(h2_desktop_platform_task_api(), task);
}
static void test_service_uplink_start_failure_cleans_network_task(void) {
  for (unsigned mode = 0; mode < 2; ++mode) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_service(&env, 1u);
    h2_atomic_store(&env.event_emitted, true);
    uplink_start_failure_t test = {.downlink = mode == 1};
    const h2_pal_task_vtable_t vt = {.start = failing_uplink_start,
                                     .join = failing_uplink_join};
    const h2_pal_task_api_t tasks = {.user = &test, .vtable = &vt};
    service->config.task = &tasks;
    assert(h2_gizclaw_service_start(service) == H2_PAL_ERR_TASK);
    assert(test.starts == 2u + mode && test.joins == 1u + mode);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

typedef struct playback_test {
  pthread_t app_thread;
  download_test_wire_t* wire;
  h2_atomic_bool_t blocked;
  h2_atomic_uint_t calls;
  h2_pal_result_t result;
  uint8_t pcm[1280];
  size_t len;
} playback_test_t;

static h2_pal_result_t playback_idle_read(void* user, uint8_t* pcm,
                                          size_t capacity, size_t* out_len) {
  (void)user;
  (void)pcm;
  (void)capacity;
  *out_len = 0;
  return H2_PAL_ERR_WOULD_BLOCK;
}

static h2_pal_result_t playback_write(void* user, const uint8_t* pcm,
                                      size_t len) {
  playback_test_t* test = user;
  assert(!pthread_equal(pthread_self(), test->app_thread));
  assert(!pthread_equal(pthread_self(), test->wire->network_thread));
  h2_atomic_fetch_add(&test->calls, 1);
  if (h2_atomic_load(&test->blocked)) return H2_PAL_ERR_WOULD_BLOCK;
  if (test->result != H2_PAL_OK) return test->result;
  assert(len > 0 && len <= 640 && len % 2 == 0 &&
         len <= sizeof(test->pcm) - test->len);
  memcpy(test->pcm + test->len, pcm, len);
  test->len += len;
  return H2_PAL_OK;
}

static void test_audio_play_request(void) {
  for (unsigned mode = 0; mode < 16; ++mode) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    static const h2_pal_time_vtable_t clock_vtable = {
        .get_monotonic_ms = fake_req_clock,
        .get_wall_ms = fake_valid_wall,
        .get_wall_status = fake_valid_wall_status};
    h2_pal_time_api_t clock = {.user = &env, .vtable = &clock_vtable};
    service->client_config.time =
        mode == 2 ? &clock : h2_desktop_platform_time_api();
    h2_gizclaw_async_rpc_test_set_ops(&download_test_ops);
    fixture_t fixture = {0};
    make_packet(&fixture, 1);
    headers(&fixture, 123, 1, 0, 0);
    packet_page(&fixture, 4, 960, 123, 2, fixture.packet, fixture.packet_len);
    if (mode == 8) --fixture.len;
    if (mode == 9) fixture.bytes[fixture.len - 1] ^= 1;
    uint8_t metadata[128];
    pb_ostream_t output = pb_ostream_from_buffer(metadata, sizeof(metadata));
    assert(pb_encode_tag(&output, PB_WT_STRING, 1) &&
           pb_encode_string(&output, (const pb_byte_t*)(mode == 6 ? "x" : "h"),
                            1));
    const char* mime = mode == 7 ? "text/html" : "audio/ogg";
    assert(pb_encode_tag(&output, PB_WT_STRING, 2) &&
           pb_encode_string(&output, (const pb_byte_t*)mime, strlen(mime)) &&
           pb_encode_tag(&output, PB_WT_VARINT, 3) &&
           pb_encode_varint(&output, fixture.len + (mode == 13 ? 1 : 0)) &&
           pb_encode_tag(&output, PB_WT_STRING, 4) &&
           pb_encode_string(&output, (const pb_byte_t*)"w", 1));
    const uint8_t input[] = {0x0a, 1, 'h', 0x12, 1, 'w'};
    download_test_wire_t wire = {
        .method = H2_GIZCLAW_RPC_SERVER_WORKSPACE_HISTORY_AUDIO_DOWNLOAD,
        .input = {input, sizeof(input)},
        .events = {{.kind = H2_GIZCLAW_RPC_STREAM_RESPONSE,
                    .result_payload = {metadata, output.bytes_written}},
                   {.kind = H2_GIZCLAW_RPC_STREAM_DATA,
                    .data = {fixture.bytes, 17}},
                   {.kind = H2_GIZCLAW_RPC_STREAM_DATA,
                    .data = {fixture.bytes + 17, fixture.len - 17}},
                   {.kind = H2_GIZCLAW_RPC_STREAM_EOS}},
        .event_count = mode == 10 ? 3 : 4,
        .start_busy = 2,
        .finish_busy = 2};
    download_test_wire_atomics_init(&wire);
    if (mode == 12) wire.events[0].has_error = true;
    if (mode == 14) wire.events[1] = wire.events[0];
    s_download_wire = &wire;
    playback_test_t track_test = {
        .app_thread = pthread_self(),
        .wire = &wire,
        .result = mode == 4 ? H2_PAL_ERR_IO : H2_PAL_OK};
    assert(h2_atomic_bool_init(&track_test.blocked, mode <= 3 || mode == 11) ==
           H2_ATOMIC_OK);
    assert(h2_atomic_uint_init(&track_test.calls, 0u) == H2_ATOMIC_OK);
    const h2_gizclaw_track_vtable_t vt = {
        .read = mode == 0 ? playback_idle_read : NULL, .write = playback_write};
    h2_gizclaw_track_t track = {.user = &track_test, .vtable = &vt};
    if (mode != 5)
      assert(h2_gizclaw_service_set_track(service, &track) == H2_PAL_OK);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    char workspace[] = "w", history[] = "h";
    h2_gizclaw_req_t* req = NULL;
    assert(h2_gizclaw_req_create_audio_play(
               service, 1, (h2_gizclaw_str_t){workspace, 1},
               (h2_gizclaw_str_t){history, 1}, 1234, &req) == H2_PAL_OK);
    assert(wire.start_count == 0 && h2_atomic_load(&track_test.calls) == 0);
    workspace[0] = history[0] = 'x'; /* Parameters must have been copied. */
    assert(h2_gizclaw_req_do(req, NULL, NULL, NULL, NULL) ==
           (mode == 5 ? H2_PAL_ERR_INVALID_STATE : H2_PAL_OK));
    if (mode <= 3 || mode == 11) {
      for (unsigned spins = 0;
           spins < 2000 && !h2_atomic_load(&track_test.calls); ++spins)
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
      assert(h2_atomic_load(&track_test.calls) > 0);
      assert(h2_gizclaw_req_wait(req, 0) == H2_PAL_ERR_TIMEOUT);
      if (mode == 0) {
        assert_conversation_route_conflict(service);
        h2_gizclaw_req_t* conflict;
        assert(h2_gizclaw_req_create_audio_play(
                   service, 2, (h2_gizclaw_str_t){"w", 1},
                   (h2_gizclaw_str_t){"h", 1}, 1234, &conflict) == H2_PAL_OK);
        assert(h2_gizclaw_req_do(conflict, NULL, NULL, NULL, NULL) ==
               H2_PAL_ERR_BUSY);
        assert(h2_gizclaw_req_wait(conflict, 0) == H2_PAL_ERR_INVALID_STATE);
        h2_gizclaw_req_release(conflict);
        h2_atomic_store(&track_test.blocked, false);
      } else if (mode == 1)
        assert(h2_gizclaw_req_cancel(req) == H2_PAL_OK);
      else if (mode == 2)
        h2_atomic_fetch_add(&env.clock_ms, 2000);
      else if (mode == 3)
        assert(h2_gizclaw_service_unset_track(service, &track) == H2_PAL_OK);
      else {
        h2_gizclaw_req_release(req);
        req = NULL;
        assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
      }
    }
    h2_pal_result_t expected = H2_PAL_ERR_FORMAT;
    switch (mode) {
      case 0:
      case 15:
        expected = H2_PAL_OK;
        break;
      case 1:
      case 3:
        expected = H2_PAL_ERR_CLOSED;
        break;
      case 2:
        expected = H2_PAL_ERR_TIMEOUT;
        break;
      case 4:
        expected = H2_PAL_ERR_IO;
        break;
      case 5:
        expected = H2_PAL_ERR_INVALID_STATE;
        break;
      case 7:
        expected = H2_PAL_ERR_UNSUPPORTED;
        break;
      case 12:
        expected = H2_GIZCLAW_ERR_REMOTE;
        break;
    }
    if (req != NULL) {
      h2_pal_result_t rc = h2_gizclaw_req_wait(req, 2000);
      if (rc != expected)
        fprintf(stderr, "AudioPlay mode=%u rc=%d expected=%d\n", mode, rc,
                expected);
      assert(rc == expected);
    }
    assert(service->audio_play == NULL);
    if (mode == 0 || mode == 15) {
      assert(track_test.len == 640);
      int opus_error;
      OpusDecoder* decoder = opus_decoder_create(16000, 1, &opus_error);
      assert(decoder && opus_error == OPUS_OK);
      opus_int16 pcm[320];
      assert(opus_decode(decoder, fixture.packet,
                         (opus_int32)fixture.packet_len, pcm, 320, 0) == 320);
      size_t nonzero = 0;
      for (size_t i = 0; i < 320; ++i) {
        uint16_t value = (uint16_t)pcm[i];
        assert(track_test.pcm[i * 2] == (uint8_t)value &&
               track_test.pcm[i * 2 + 1] == (uint8_t)(value >> 8));
        nonzero += value != 0;
      }
      assert(nonzero > 0);
      opus_decoder_destroy(decoder);
    }
    unsigned calls = h2_atomic_load(&track_test.calls);
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 3);
    assert(calls == h2_atomic_load(&track_test.calls));
    h2_gizclaw_req_release(req);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(wire.destroy_count == (mode == 5 ? 0 : 1));
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

typedef struct conversation_test {
  h2_gizclaw_service_t* service;
  test_env_t* env;
  pthread_t app_thread, network_thread;
  h2_atomic_bool_t connected, connect_gate, bos, eos, canceled, reply_sent;
  h2_atomic_bool_t playback_blocked, echo_blocked, done;
  h2_atomic_size_t captured, written;
  h2_atomic_uint_t starts, joins;
  h2_atomic_uint_t turns_done;
  uint8_t pending[H2_GIZCLAW_CONVERSATION_OPUS_MAX_BYTES];
  size_t pending_len, read_offset, write_offset;
  /* REPLY_AUDIO_STARTED events the hook observed. */
  unsigned audio_started;
  uint8_t output[16000];
  h2_atomic_size_t packets;
  unsigned event_close_count, mode;
  unsigned bos_attempts, eos_attempts, audio_bos_attempts;
  h2_atomic_bool_t input_ack, audio_bos, audio_eos;
  uint64_t sent_sequence;
  unsigned ack_reads;
  unsigned reply_events;
  bool reply_audio_bos_sent;
  bool pre_bos_audio_discarded;
  unsigned reply_text_ends, transcript_text_ends;
  h2_atomic_bool_t small_buffer_rejected;
  unsigned filler_callbacks;
  unsigned loss_markers;
  h2_pal_result_t result;
  char stream[64];
  /* Mode 20: the library-owned speaker Track, read by the app thread. */
  h2_gizclaw_track_t* owned_track;
  /* Mode 20: one echoed packet, sent again by the "server" after release. */
  uint8_t server_packet[H2_GIZCLAW_CONVERSATION_OPUS_MAX_BYTES];
  size_t server_packet_len;
  unsigned server_packets;
  /* A push-to-talk server answers after the input end: echoes wait here. */
  uint8_t held[32][H2_GIZCLAW_CONVERSATION_OPUS_MAX_BYTES];
  size_t held_len[32];
  unsigned held_count, held_next;
} conversation_test_t;

static void conversation_test_atomics_init(conversation_test_t* value) {
  assert(h2_atomic_bool_init(&value->connected, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->connect_gate, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->bos, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->eos, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->canceled, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->reply_sent, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->playback_blocked, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->echo_blocked, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->done, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_size_init(&value->captured, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_size_init(&value->written, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->starts, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->joins, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->turns_done, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->input_ack, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->audio_bos, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->audio_eos, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->small_buffer_rejected, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_size_init(&value->packets, 0u) == H2_ATOMIC_OK);
}

static conversation_test_t* s_conversation;

static void conversation_test_probe(conversation_test_t* test) {
  static const char tag;
  probe_test_t state = {.env = test->env};
  probe_test_atomics_init(&state);
  test->env->rpc_result = H2_PAL_OK;
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_send_internal(test->service, 999, 1000, &tag,
                                             probe_send, probe_destroy, &state,
                                             &request) == H2_PAL_OK);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(request, 1000) == H2_PAL_OK);
  h2_gizclaw_req_release(request);
  wait_for_count(&state.destroys, 1u);
  assert(h2_atomic_load(&state.destroys) == 1);
}

static void conversation_test_filler(void* user) {
  conversation_test_t* test = user;
  assert(pthread_equal(pthread_self(), test->app_thread));
  ++test->filler_callbacks;
}

static size_t conversation_test_notification_count(conversation_test_t* test) {
  h2_gizclaw_service_t* service = test->service;
  assert(h2_pal_mutex_lock(service->config.sync, service->mutex) == H2_PAL_OK);
  size_t count = service->queued_event_count;
  assert(h2_pal_mutex_unlock(service->config.sync, service->mutex) ==
         H2_PAL_OK);
  return count;
}

static h2_pal_result_t conversation_test_connect(h2_gizclaw_client_t* client) {
  conversation_test_t* test = s_conversation;
  test->network_thread = pthread_self();
  while (!h2_atomic_load(&test->connect_gate))
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  assert(h2_gizclaw_test_replace_event_stream(
             client, (gzc_event_stream_t*)test) == NULL);
  h2_atomic_store(&test->connected, true);
  return H2_PAL_OK;
}

static int conversation_test_send(void* user, gzc_event_stream_t* stream,
                                  const gzc_peer_event_t* event) {
  conversation_test_t* test = user;
  assert(stream == (gzc_event_stream_t*)test);
  assert(pthread_equal(pthread_self(), test->network_thread));
  if (event->type == gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_BOS) {
    assert(event->payload.bos.sequence == test->sent_sequence);
    if (event->payload.bos.kind ==
        gizclaw_events_v1_StreamKind_STREAM_KIND_AUDIO) {
      assert(h2_atomic_load(&test->bos) && !h2_atomic_load(&test->audio_bos));
      assert(strcmp(event->payload.bos.mime_type, "audio/opus") == 0);
      assert(strcmp(event->payload.bos.stream_id, test->stream) == 0);
      assert(!h2_atomic_load(&test->eos));
      if (test->mode == 27 && ++test->audio_bos_attempts <= 3u)
        return GZC_ERR_WOULD_BLOCK;
      h2_atomic_store(&test->audio_bos, true);
    } else {
      assert(event->payload.bos.kind ==
             gizclaw_events_v1_StreamKind_STREAM_KIND_UNSPECIFIED);
      assert(event->payload.bos.mime_type[0] == '\0');
      assert(!h2_atomic_load(&test->bos));
      assert(event->payload.bos.sequence == 0u);
      if (test->bos_attempts++ != 0)
        assert(strcmp(test->stream, event->payload.bos.stream_id) == 0);
      snprintf(test->stream, sizeof(test->stream), "%s",
               event->payload.bos.stream_id);
      if (test->mode == 4 && test->bos_attempts <= 3) {
        assert(h2_atomic_load(&test->captured) == 0);
        return test->bos_attempts % 2 ? GZC_ERR_WOULD_BLOCK : GZC_ERR_TIMEOUT;
      }
      h2_atomic_store(&test->bos, true);
    }
  } else {
    assert(event->type == gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_EOS);
    assert(h2_atomic_load(&test->bos));
    assert(event->payload.eos.sequence == test->sent_sequence);
    assert(strcmp(event->payload.eos.stream_id, test->stream) == 0);
    if (event->payload.eos.kind ==
        gizclaw_events_v1_StreamKind_STREAM_KIND_AUDIO) {
      assert(h2_atomic_load(&test->audio_bos) &&
             !h2_atomic_load(&test->audio_eos));
      assert(strcmp(event->payload.eos.mime_type, "audio/opus") == 0);
      h2_atomic_store(&test->audio_eos, true);
    } else {
      assert(event->payload.eos.kind ==
             gizclaw_events_v1_StreamKind_STREAM_KIND_UNSPECIFIED);
      assert(event->payload.eos.mime_type[0] == '\0');
      if (test->mode == 4 && ++test->eos_attempts <= 3)
        return GZC_ERR_WOULD_BLOCK;
      if (event->payload.eos.has_error)
        h2_atomic_store(&test->canceled, true);
      else if (h2_atomic_load(&test->audio_bos))
        assert(h2_atomic_load(&test->audio_eos));
      h2_atomic_store(&test->eos, true);
    }
  }
  ++test->sent_sequence;
  return GZC_OK;
}

static int conversation_test_read_event(void* user, gzc_event_stream_t* stream,
                                        int timeout, gzc_peer_event_t* event) {
  conversation_test_t* test = user;
  if (test->mode == 28u) return GZC_ERR_WOULD_BLOCK;
  (void)timeout;
  assert(stream == (gzc_event_stream_t*)test);
  if (h2_atomic_load(&test->audio_bos) && !h2_atomic_load(&test->input_ack)) {
    assert(h2_atomic_load(&test->packets) == 0 && test->pending_len == 0);
    ++test->ack_reads;
    if (test->mode == 5 || test->mode == 21 ||
        (test->mode == 0 && test->ack_reads < 8))
      return GZC_ERR_WOULD_BLOCK;
    *event = (gzc_peer_event_t)gizclaw_events_v1_PeerEvent_init_zero;
    event->version = GZC_PEER_EVENT_VERSION;
    /* A canceled input's delayed reply precedes the next input's READY.
     * None of these events may pin its route or terminate the new input. */
    if (test->mode == 24 && test->ack_reads <= 3) {
      if (test->ack_reads == 1) {
        event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_BOS;
        event->which_payload = gizclaw_events_v1_PeerEvent_bos_tag;
        snprintf(event->payload.bos.stream_id,
                 sizeof(event->payload.bos.stream_id), "canceled-reply");
        event->payload.bos.kind = gizclaw_events_v1_StreamKind_STREAM_KIND_TEXT;
      } else if (test->ack_reads == 2) {
        event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_TEXT_DONE;
        event->which_payload = gizclaw_events_v1_PeerEvent_text_done_tag;
        snprintf(event->payload.text_done.stream_id,
                 sizeof(event->payload.text_done.stream_id), "canceled-reply");
      } else {
        event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_EOS;
        event->which_payload = gizclaw_events_v1_PeerEvent_eos_tag;
        snprintf(event->payload.eos.stream_id,
                 sizeof(event->payload.eos.stream_id), "canceled-reply");
      }
      return GZC_OK;
    }
    if ((test->mode == 8 || test->mode == 22 || test->mode == 23) &&
        test->ack_reads == 1) {
      if (test->mode == 8 || test->mode == 22) {
        event->type =
            gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_TEXT_DELTA;
        event->which_payload = gizclaw_events_v1_PeerEvent_text_delta_tag;
        snprintf(event->payload.text_delta.stream_id,
                 sizeof(event->payload.text_delta.stream_id), "%s",
                 test->stream);
        snprintf(event->payload.text_delta.text,
                 sizeof(event->payload.text_delta.text), "before-ready");
      } else {
        event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_EOS;
        event->which_payload = gizclaw_events_v1_PeerEvent_eos_tag;
        snprintf(event->payload.eos.stream_id,
                 sizeof(event->payload.eos.stream_id), "%s", test->stream);
        event->payload.eos.has_error = true;
        snprintf(event->payload.eos.error.code,
                 sizeof(event->payload.eos.error.code), "INPUT_DENIED");
      }
      return GZC_OK;
    }
    event->type =
        gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_AUDIO_INPUT_READY;
    event->which_payload = gizclaw_events_v1_PeerEvent_audio_input_ready_tag;
    const bool wrong = test->mode == 0 && test->ack_reads == 8;
    snprintf(event->payload.audio_input_ready.stream_id,
             sizeof(event->payload.audio_input_ready.stream_id), "%s",
             wrong ? "old-stream" : test->stream);
    if (!wrong) h2_atomic_store(&test->input_ack, true);
    return GZC_OK;
  }
  if (h2_atomic_load(&test->input_ack) && !test->reply_audio_bos_sent) {
    *event = (gzc_peer_event_t)gizclaw_events_v1_PeerEvent_init_zero;
    event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_BOS;
    event->which_payload = gizclaw_events_v1_PeerEvent_bos_tag;
    event->payload.bos.kind = gizclaw_events_v1_StreamKind_STREAM_KIND_AUDIO;
    snprintf(event->payload.bos.label, sizeof(event->payload.bos.label),
             "assistant");
    snprintf(event->payload.bos.stream_id, sizeof(event->payload.bos.stream_id),
             "%s%s", test->stream,
             test->mode == 15 || test->mode == 16 || test->mode == 20
                 ? ":turn-one"
                 : "");
    test->reply_audio_bos_sent = true;
    return GZC_OK;
  }
  if (test->mode == 20) {
    /* Realtime barge-in with all twelve first-burst packets already echoed:
     * 0 BOS turn-one, 1 TEXT_DELTA turn-one, 2 BOS turn-two (interrupts
     * turn-one), 3 late EOS{STREAM_INTERRUPTED} turn-one (dropped), then
     * after the second burst and the input commit: 4 TEXT_DONE turn-two,
     * 5 EOS turn-two (terminal). */
    unsigned stage = test->reply_events;
    if (stage >= 6 || h2_atomic_load(&test->packets) < 12u ||
        (stage >= 4 &&
         (h2_atomic_load(&test->packets) < 16u || !h2_atomic_load(&test->eos))))
      return GZC_ERR_WOULD_BLOCK;
    ++test->reply_events;
    memset(event, 0, sizeof(*event));
    event->version = GZC_PEER_EVENT_VERSION;
    char id[64];
    snprintf(id, sizeof(id), "%s:%s", test->stream,
             stage == 0 || stage == 1 || stage == 3 ? "turn-one" : "turn-two");
    if (stage == 0 || stage == 2) {
      event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_BOS;
      event->which_payload = gizclaw_events_v1_PeerEvent_bos_tag;
      snprintf(event->payload.bos.stream_id,
               sizeof(event->payload.bos.stream_id), "%s", id);
      snprintf(event->payload.bos.label, sizeof(event->payload.bos.label),
               "assistant");
      event->payload.bos.kind = gizclaw_events_v1_StreamKind_STREAM_KIND_AUDIO;
    } else if (stage == 1) {
      event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_TEXT_DELTA;
      event->which_payload = gizclaw_events_v1_PeerEvent_text_delta_tag;
      snprintf(event->payload.text_delta.stream_id,
               sizeof(event->payload.text_delta.stream_id), "%s", id);
      snprintf(event->payload.text_delta.label,
               sizeof(event->payload.text_delta.label), "assistant");
      snprintf(event->payload.text_delta.text,
               sizeof(event->payload.text_delta.text), "reply");
    } else if (stage == 4) {
      event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_TEXT_DONE;
      event->which_payload = gizclaw_events_v1_PeerEvent_text_done_tag;
      snprintf(event->payload.text_done.stream_id,
               sizeof(event->payload.text_done.stream_id), "%s", id);
      snprintf(event->payload.text_done.label,
               sizeof(event->payload.text_done.label), "assistant");
      snprintf(event->payload.text_done.text,
               sizeof(event->payload.text_done.text), "reply");
    } else {
      event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_EOS;
      event->which_payload = gizclaw_events_v1_PeerEvent_eos_tag;
      snprintf(event->payload.eos.stream_id,
               sizeof(event->payload.eos.stream_id), "%s", id);
      snprintf(event->payload.eos.label, sizeof(event->payload.eos.label),
               "assistant");
      event->payload.eos.kind = gizclaw_events_v1_StreamKind_STREAM_KIND_AUDIO;
      if (stage == 3) {
        event->payload.eos.has_error = true;
        snprintf(event->payload.eos.error.code,
                 sizeof(event->payload.eos.error.code), "STREAM_INTERRUPTED");
      }
    }
    return GZC_OK;
  }
  if (test->mode == 15 || test->mode == 16) {
    unsigned stage = test->reply_events;
    bool second = stage >= 8;
    bool transcript = stage == 0 || stage == 1 || stage == 8 || stage == 9;
    if (stage >= 15 ||
        h2_atomic_load(&test->packets) < (stage >= 11 ? 4u : 2u) ||
        h2_atomic_load(&test->canceled) ||
        (stage == 14 && test->mode == 15 && !h2_atomic_load(&test->eos)))
      return GZC_ERR_WOULD_BLOCK;
    ++test->reply_events;
    memset(event, 0, sizeof(*event));
    event->version = GZC_PEER_EVENT_VERSION;
    bool stale = stage == 7 || stage == 11 || stage == 12;
    char route_id[64];
    snprintf(route_id, sizeof(route_id), "%s:%s", test->stream,
             second && !stale ? "turn-two" : "turn-one");
    const char* id =
        transcript ? (second ? "transcript-two" : "transcript-one") : route_id;
    const char* label = transcript ? "transcript" : "assistant";
    if (stage == 0 || stage == 2 || stage == 8 || stage == 10) {
      event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_BOS;
      event->which_payload = gizclaw_events_v1_PeerEvent_bos_tag;
      snprintf(event->payload.bos.stream_id,
               sizeof(event->payload.bos.stream_id), "%s", id);
      snprintf(event->payload.bos.label, sizeof(event->payload.bos.label), "%s",
               label);
      event->payload.bos.kind =
          transcript ? gizclaw_events_v1_StreamKind_STREAM_KIND_TEXT
                     : gizclaw_events_v1_StreamKind_STREAM_KIND_AUDIO;
    } else if (stage == 3) {
      event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_TEXT_DELTA;
      event->which_payload = gizclaw_events_v1_PeerEvent_text_delta_tag;
      snprintf(event->payload.text_delta.stream_id,
               sizeof(event->payload.text_delta.stream_id), "%s", id);
      snprintf(event->payload.text_delta.label,
               sizeof(event->payload.text_delta.label), "%s", label);
      snprintf(event->payload.text_delta.text,
               sizeof(event->payload.text_delta.text), "reply");
    } else if (stage == 1 || stage == 5 || stage == 7 || stage == 9 ||
               stage == 12 || stage == 13) {
      event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_TEXT_DONE;
      event->which_payload = gizclaw_events_v1_PeerEvent_text_done_tag;
      snprintf(event->payload.text_done.stream_id,
               sizeof(event->payload.text_done.stream_id), "%s", id);
      snprintf(event->payload.text_done.label,
               sizeof(event->payload.text_done.label), "%s", label);
      snprintf(event->payload.text_done.text,
               sizeof(event->payload.text_done.text), "%s",
               stale        ? "stale"
               : stage == 5 ? ""
               : transcript ? "heard"
                            : "reply");
    } else {
      event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_EOS;
      event->which_payload = gizclaw_events_v1_PeerEvent_eos_tag;
      snprintf(event->payload.eos.stream_id,
               sizeof(event->payload.eos.stream_id), "%s", id);
      snprintf(event->payload.eos.label, sizeof(event->payload.eos.label), "%s",
               label);
      if (!transcript)
        event->payload.eos.kind =
            gizclaw_events_v1_StreamKind_STREAM_KIND_AUDIO;
    }
    return GZC_OK;
  }
  if (test->mode == 6 && test->reply_events == 0 &&
      test->reply_audio_bos_sent) {
    /* A downstream stream ends in an error while our input is still being
     * sent. It is not an error of this conversation. */
    ++test->reply_events;
    memset(event, 0, sizeof(*event));
    event->version = GZC_PEER_EVENT_VERSION;
    event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_EOS;
    event->which_payload = gizclaw_events_v1_PeerEvent_eos_tag;
    event->payload.eos.kind = gizclaw_events_v1_StreamKind_STREAM_KIND_AUDIO;
    snprintf(event->payload.eos.stream_id, sizeof(event->payload.eos.stream_id),
             "reply-1");
    snprintf(event->payload.eos.label, sizeof(event->payload.eos.label),
             "assistant");
    event->payload.eos.has_error = true;
    snprintf(event->payload.eos.error.code,
             sizeof(event->payload.eos.error.code), "TEST_REMOTE_ERROR");
    event->payload.eos.error.retryable = true;
    return GZC_OK;
  }
  if ((test->mode == 13 || test->mode == 14) && h2_atomic_load(&test->bos) &&
      test->reply_events == 0) {
    ++test->reply_events;
    memset(event, 0, sizeof(*event));
    event->version = GZC_PEER_EVENT_VERSION;
    event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_TEXT_DELTA;
    event->which_payload = gizclaw_events_v1_PeerEvent_text_delta_tag;
    snprintf(event->payload.text_delta.stream_id,
             sizeof(event->payload.text_delta.stream_id), "%s", test->stream);
    snprintf(event->payload.text_delta.text,
             sizeof(event->payload.text_delta.text), "borrowed-wire-text");
    return GZC_OK;
  }
  if (!h2_atomic_load(&test->eos) || h2_atomic_load(&test->canceled) ||
      h2_atomic_load(&test->reply_sent))
    return GZC_ERR_WOULD_BLOCK;
  bool transcript = test->mode == 7 && test->reply_events == 0;
  ++test->reply_events;
  if (!transcript) h2_atomic_store(&test->reply_sent, true);
  memset(event, 0, sizeof(*event));
  event->version = GZC_PEER_EVENT_VERSION;
  event->type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_EOS;
  event->which_payload = gizclaw_events_v1_PeerEvent_eos_tag;
  event->payload.eos.kind = gizclaw_events_v1_StreamKind_STREAM_KIND_AUDIO;
  snprintf(event->payload.eos.stream_id, sizeof(event->payload.eos.stream_id),
           "%s", test->stream);
  snprintf(event->payload.eos.label, sizeof(event->payload.eos.label), "%s",
           transcript ? "transcript" : "assistant");
  return GZC_OK;
}

static void conversation_test_close_event(void* user,
                                          gzc_event_stream_t* stream) {
  conversation_test_t* test = user;
  assert(stream == (gzc_event_stream_t*)test);
  ++test->event_close_count;
}

static int conversation_test_read_packet(void* user, gzc_client_t* client,
                                         int timeout, uint8_t* protocol,
                                         gzc_buf_t* payload) {
  (void)user;
  (void)client;
  (void)timeout;
  (void)protocol;
  (void)payload;
  assert(!"Conversation must receive RTP through PAL Track, not raw packets");
  return GZC_ERR_WOULD_BLOCK;
}

/* Whether the fake server still holds its echo. Releasing push-to-talk
 * clears buffered audio, so a reply that overlapped the release would make
 * the played amount depend on timing. Realtime turns (16, the first turn of
 * 15) and the release test (20) answer while the input is open. */
static bool conversation_test_holds_reply(conversation_test_t* test) {
  if (h2_atomic_load(&test->eos) || test->mode == 16 || test->mode == 20)
    return false;
  return !(test->mode == 15 && h2_atomic_load(&test->turns_done) == 0u);
}

static h2_pal_result_t conversation_test_poll(h2_gizclaw_client_t* client,
                                              int timeout) {
  (void)client;
  (void)timeout;
  conversation_test_t* test = s_conversation;
  if (!test->reply_audio_bos_sent) {
    /* Bytes that are not a valid Opus packet reach the downlink like any
     * other audio and are dropped by the decoder; a full ring refuses them. */
    const uint8_t stale[] = {0xff};
    const h2_pal_result_t stale_rc = h2_gizclaw_service_media_write_opus(
        test->service, stale, sizeof(stale));
    assert(stale_rc == H2_PAL_OK || stale_rc == H2_PAL_ERR_WOULD_BLOCK);
    test->pre_bos_audio_discarded = true;
    return H2_PAL_ERR_WOULD_BLOCK;
  }

  if (test->mode == 4 && !h2_atomic_load(&test->small_buffer_rejected)) {
    size_t len = 99;
    h2_pal_result_t rc = h2_gizclaw_service_media_read_opus(
        test->service, test->pending, 1, &len);
    assert(len == 0);
    if (rc == H2_PAL_ERR_WOULD_BLOCK) return rc;
    assert(rc == H2_PAL_ERR_INVALID_ARG);
    h2_atomic_store(&test->small_buffer_rejected, true);
  }
  if (test->pending_len == 0) {
    h2_pal_result_t rc = h2_gizclaw_service_media_read_opus(
        test->service, test->pending, sizeof(test->pending),
        &test->pending_len);
    assert(rc == H2_PAL_OK || rc == H2_PAL_ERR_WOULD_BLOCK);
  }
  /* Mode 19: after the first echoed packet the transport reports an RTP
   * loss (opus == NULL, len == 0). It must reach the decoder as a PLC frame
   * and the following valid packets must still play. */
  if (test->mode == 19 && h2_atomic_load(&test->packets) == 1u &&
      test->loss_markers == 0u) {
    h2_pal_result_t rc =
        h2_gizclaw_service_media_write_opus(test->service, NULL, 0u);
    if (rc == H2_PAL_ERR_WOULD_BLOCK) return rc;
    assert(rc == H2_PAL_OK);
    test->loss_markers = 1u;
  }
  if (test->mode == 20 && h2_atomic_load(&test->eos) &&
      test->server_packets < 4u) {
    /* The input end is on the wire; the server's audio keeps coming and
     * plays although the request is complete. */
    assert(test->server_packet_len != 0u);
    h2_pal_result_t rc = h2_gizclaw_service_media_write_opus(
        test->service, test->server_packet, test->server_packet_len);
    if (rc == H2_PAL_OK) ++test->server_packets;
    return H2_PAL_ERR_WOULD_BLOCK;
  }
  if (!conversation_test_holds_reply(test) &&
      test->held_next < test->held_count) {
    const unsigned i = test->held_next;
    h2_pal_result_t rc = h2_gizclaw_service_media_write_opus(
        test->service, test->held[i], test->held_len[i]);
    if (rc == H2_PAL_ERR_WOULD_BLOCK) {
      h2_atomic_store(&test->echo_blocked, true);
    } else {
      assert(rc == H2_PAL_OK);
      if (test->server_packet_len == 0u) {
        memcpy(test->server_packet, test->held[i], test->held_len[i]);
        test->server_packet_len = test->held_len[i];
      }
      ++test->held_next;
      h2_atomic_fetch_add(&test->packets, 1u);
    }
    return H2_PAL_ERR_WOULD_BLOCK;
  }
  if (test->pending_len != 0) {
    assert(h2_atomic_load(&test->bos) && h2_atomic_load(&test->input_ack));
    /* The second realtime turn's audio follows the second stream's
     * events (stage 10). */
    if ((test->mode == 15 || test->mode == 16) &&
        h2_atomic_load(&test->packets) + test->held_count >= 2u &&
        test->reply_events < 11u)
      return H2_PAL_ERR_WOULD_BLOCK;
    if (conversation_test_holds_reply(test)) {
      assert(test->held_count < 32u);
      memcpy(test->held[test->held_count], test->pending, test->pending_len);
      test->held_len[test->held_count++] = test->pending_len;
      test->pending_len = 0;
      return H2_PAL_ERR_WOULD_BLOCK;
    }
    h2_pal_result_t rc = h2_gizclaw_service_media_write_opus(
        test->service, test->pending, test->pending_len);
    if (rc == H2_PAL_ERR_WOULD_BLOCK)
      h2_atomic_store(&test->echo_blocked, true);
    else {
      assert(rc == H2_PAL_OK);
      if (test->server_packet_len == 0u) {
        memcpy(test->server_packet, test->pending, test->pending_len);
        test->server_packet_len = test->pending_len;
      }
      test->pending_len = 0;
      h2_atomic_fetch_add(&test->packets, 1u);
    }
  }
  return H2_PAL_ERR_WOULD_BLOCK;
}

static h2_pal_result_t conversation_test_track_read(void* user, uint8_t* pcm,
                                                    size_t capacity,
                                                    size_t* len) {
  conversation_test_t* test = user;
  assert(h2_atomic_load(&test->bos));
  assert(!pthread_equal(pthread_self(), test->app_thread));
  assert(!pthread_equal(pthread_self(), test->network_thread));
  if (test->mode == 13 || test->mode == 14 || test->mode == 26)
    return H2_PAL_ERR_WOULD_BLOCK;
  if (test->mode == 2 && test->read_offset != 0) return H2_PAL_ERR_CLOSED;
  if (test->mode == 25 && test->read_offset != 0) return H2_PAL_ERR_INVALID_ARG;
  const bool multi_turn = test->mode == 15 || test->mode == 16;
  /* Mode 18 echoes more reply chunks than the hook ring holds (8 x 1280 B =
   * 16 chunks) so a stalled hook consumer is actually exercised. */
  const size_t total = multi_turn         ? 4u * 640u
                       : test->mode == 18 ? 20u * 640u
                                          : 12u * 640u + 100u;
  if (multi_turn && test->read_offset == 2u * 640u &&
      h2_atomic_load(&test->turns_done) == 0u)
    return H2_PAL_ERR_WOULD_BLOCK;
  if (test->read_offset == total) return H2_PAL_ERR_WOULD_BLOCK;
  *len = capacity < 100 ? capacity : 100;
  if (*len > total - test->read_offset) *len = total - test->read_offset;
  if (multi_turn && test->read_offset < 2u * 640u &&
      *len > 2u * 640u - test->read_offset)
    *len = 2u * 640u - test->read_offset;
  for (size_t i = 0; i < *len; ++i)
    pcm[i] = (uint8_t)((test->read_offset + i) % 127);
  test->read_offset += *len;
  h2_atomic_store(&test->captured, test->read_offset);
  return H2_PAL_OK;
}

static h2_pal_result_t conversation_test_track_write(void* user,
                                                     const uint8_t* pcm,
                                                     size_t len) {
  conversation_test_t* test = user;
  assert(!pthread_equal(pthread_self(), test->app_thread));
  assert(!pthread_equal(pthread_self(), test->network_thread));
  if (h2_atomic_load(&test->playback_blocked)) return H2_PAL_ERR_WOULD_BLOCK;
  assert(len && len <= 640 && len <= sizeof(test->output) - test->write_offset);
  memcpy(test->output + test->write_offset, pcm, len);
  test->write_offset += len;
  h2_atomic_store(&test->written, test->write_offset);
  return H2_PAL_OK;
}

static h2_pal_result_t conversation_test_hook(
    void* user, h2_gizclaw_conversation_t* conversation,
    const h2_gizclaw_conversation_event_t* event) {
  conversation_test_t* test = user;
  assert(pthread_equal(pthread_self(), test->app_thread));
  /* Only text and the refusal of our own input reach the hook. */
  assert(event->kind == H2_GIZCLAW_CONVERSATION_EVENT_TEXT_DELTA ||
         event->kind == H2_GIZCLAW_CONVERSATION_EVENT_TEXT_DONE ||
         event->kind == H2_GIZCLAW_CONVERSATION_EVENT_ERROR);
  if (test->mode == 15 || test->mode == 16) {
    if (event->kind == H2_GIZCLAW_CONVERSATION_EVENT_TEXT_DONE) {
      assert(
          event->text_len == 0u ||
          (event->text_len == 5u && (memcmp(event->text, "reply", 5u) == 0 ||
                                     memcmp(event->text, "heard", 5u) == 0 ||
                                     memcmp(event->text, "stale", 5u) == 0)));
      if (event->text_len == 5u && memcmp(event->text, "heard", 5u) == 0)
        ++test->transcript_text_ends;
      else
        ++test->reply_text_ends;
    }
  }
  if (test->mode == 8 &&
      event->kind == H2_GIZCLAW_CONVERSATION_EVENT_TEXT_DELTA)
    return H2_PAL_ERR_IO; /* A failing hook aborts the generation. */
  if (test->mode == 22 &&
      event->kind == H2_GIZCLAW_CONVERSATION_EVENT_TEXT_DELTA) {
    assert(event->text_len == strlen("before-ready") &&
           memcmp(event->text, "before-ready", event->text_len) == 0);
    ++test->reply_text_ends;
  }
  if (test->mode == 13 || test->mode == 14) {
    assert(event->kind == H2_GIZCLAW_CONVERSATION_EVENT_TEXT_DELTA);
    assert(event->text_len == strlen("borrowed-wire-text"));
    if (test->mode == 13) {
      assert(h2_gizclaw_conversation_cancel(conversation) == H2_PAL_OK);
      conversation_test_probe(test);
      for (unsigned i = 0;
           i < 1000 && h2_atomic_load(&test->service->media_request) != NULL;
           ++i)
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
    } else {
      assert(h2_gizclaw_service_stop(test->service) == H2_PAL_OK);
    }
    assert(h2_atomic_load(&test->service->media_request) == NULL);
    /* The network has freed its wire state while this hook is still running. */
    assert(memcmp(event->text, "borrowed-wire-text", event->text_len) == 0);
  }
  return H2_PAL_OK;
}

static void conversation_test_complete(
    void* user, h2_gizclaw_conversation_t* conversation,
    const h2_gizclaw_operation_result_t* result) {
  (void)conversation;
  conversation_test_t* test = user;
  assert(pthread_equal(pthread_self(), test->app_thread));
  if (test->mode == 23) {
    assert(strcmp(result->error_code, "INPUT_DENIED") == 0);
    assert(!result->retryable);
  } else {
    assert(result->error_code[0] == '\0');
    assert(!result->retryable);
  }
  test->result = result->result;
  h2_atomic_store(&test->done, true);
}

static int conversation_test_start_task(void* user,
                                        const h2_pal_task_options_t* options,
                                        h2_pal_task_entry_t entry, void* ctx,
                                        h2_pal_task_t** out) {
  conversation_test_t* test = user;
  h2_atomic_fetch_add(&test->starts, 1);
  return h2_pal_task_start(h2_desktop_platform_task_api(), options, entry, ctx,
                           out);
}
static int conversation_test_join_task(void* user, h2_pal_task_t* task) {
  conversation_test_t* test = user;
  h2_atomic_fetch_add(&test->joins, 1);
  return h2_pal_task_join(h2_desktop_platform_task_api(), task);
}

/* The Conversation takes every downstream event while it is active; only
 * READY is checked, against our own input. Stream IDs of any length and any
 * boundary order are fine: none of them carries state. */
static void test_conversation_accepts_downstream_events(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 2u);
  h2_gizclaw_conversation_t* conversation = NULL;
  assert(h2_gizclaw_conversation_create(
             service, (h2_gizclaw_str_t){"workspace", 9u}, NULL, NULL, NULL,
             &conversation) == H2_PAL_OK);
  const int types[] = {
      gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_BOS,
      gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_TEXT_DELTA,
      gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_TEXT_DONE,
      gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_EOS,
  };
  const size_t lengths[] = {0u, 1u, 64u, 127u};
  for (size_t t = 0u; t < sizeof(types) / sizeof(types[0]); ++t) {
    for (size_t l = 0u; l < sizeof(lengths) / sizeof(lengths[0]); ++l) {
      gzc_peer_event_t event = {0};
      event.type = types[t];
      memset(event.payload.eos.stream_id, 'a', lengths[l]);
      assert(h2_gizclaw_conversation_accepts_peer_event_internal(conversation,
                                                                 &event));
    }
  }
  gzc_peer_event_t ready = {0};
  ready.type =
      gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_AUDIO_INPUT_READY;
  snprintf(ready.payload.audio_input_ready.stream_id,
           sizeof(ready.payload.audio_input_ready.stream_id), "not-ours");
  assert(!h2_gizclaw_conversation_accepts_peer_event_internal(conversation,
                                                              &ready));
  h2_gizclaw_conversation_release(conversation);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void assert_downlink_counters(h2_gizclaw_service_t* service,
                                     uint_least32_t received,
                                     uint_least32_t no_track,
                                     uint_least32_t waiting_for_bos,
                                     uint_least32_t ring_full) {
  const h2_gizclaw_conversation_downlink_counters_t counters =
      h2_gizclaw_conversation_downlink_counters_internal(service);
  assert(counters.received == received);
  assert(counters.dropped_no_track == no_track);
  assert(counters.dropped_waiting_for_bos == waiting_for_bos);
  assert(counters.dropped_ring_full == ring_full);
}

static void test_conversation_downlink_counters(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 2u);
  const uint8_t packet[3] = {0xf8, 0xff, 0xfe};
  assert_downlink_counters(NULL, 0u, 0u, 0u, 0u);
  assert(h2_gizclaw_service_media_write_opus(service, packet, sizeof(packet)) ==
         H2_PAL_OK);
  assert_downlink_counters(service, 0u, 0u, 0u, 0u);

  h2_gizclaw_conversation_t* conversation = NULL;
  assert(h2_gizclaw_conversation_create(
             service, (h2_gizclaw_str_t){"workspace", 9u}, NULL, NULL, NULL,
             &conversation) == H2_PAL_OK);
  assert_downlink_counters(service, 0u, 0u, 0u, 0u);
  assert(h2_gizclaw_service_media_write_opus(NULL, packet, sizeof(packet)) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_service_media_write_opus(service, NULL, 1u) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_service_media_write_opus(
             service, packet, H2_GIZCLAW_CONVERSATION_OPUS_MAX_BYTES + 1u) ==
         H2_PAL_ERR_INVALID_ARG);
  assert_downlink_counters(service, 0u, 0u, 0u, 0u);
  assert(h2_gizclaw_service_media_write_opus(service, packet, sizeof(packet)) ==
         H2_PAL_OK);
  assert_downlink_counters(service, 1u, 0u, 0u, 0u);
  assert(h2_gizclaw_test_downlink_frames(service) == 1u);
  /* A loss marker is a valid ingress call, not an invalid empty packet. */
  assert(h2_gizclaw_service_media_write_opus(service, NULL, 0u) == H2_PAL_OK);
  assert_downlink_counters(service, 2u, 0u, 0u, 0u);
  assert(h2_gizclaw_test_downlink_frames(service) == 2u);
  h2_gizclaw_conversation_downlink_interrupt_internal(service);
  h2_gizclaw_conversation_release(conversation);
  assert_downlink_counters(service, 2u, 0u, 0u, 0u);
  assert(h2_gizclaw_conversation_create(
             service, (h2_gizclaw_str_t){"workspace", 9u}, NULL, NULL, NULL,
             &conversation) == H2_PAL_OK);
  assert_downlink_counters(service, 2u, 0u, 0u, 0u);
  h2_gizclaw_conversation_release(conversation);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

/* Downlink policy without a running worker: packets are dropped while
 * another request owns the Track, the 32-slot ring then fills and refuses
 * further packets, and an interrupt empties it and drops what follows until
 * the next downstream audio BOS. */
static void test_conversation_downlink_policy(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 2u);
  h2_gizclaw_conversation_t* conversation = NULL;
  assert(h2_gizclaw_conversation_create(
             service, (h2_gizclaw_str_t){"workspace", 9u}, NULL, NULL, NULL,
             &conversation) == H2_PAL_OK);
  const uint8_t packet[3] = {0xf8, 0xff, 0xfe};
  for (unsigned owner = 0u; owner < 2u; ++owner) {
    assert(h2_pal_mutex_lock(service->config.sync, service->mutex) ==
           H2_PAL_OK);
    if (owner == 0u)
      service->audio_play = (struct h2_gizclaw_audio_play*)(uintptr_t)1u;
    else
      h2_atomic_store(&service->speech_request,
                      (struct h2_gizclaw_speech_context*)(uintptr_t)1u);
    assert(h2_pal_mutex_unlock(service->config.sync, service->mutex) ==
           H2_PAL_OK);
    /* Even while closed, Track ownership is the first rejection reason. */
    h2_gizclaw_conversation_downlink_interrupt_internal(service);
    for (unsigned i = 0u; i < 40u; ++i)
      assert(h2_gizclaw_service_media_write_opus(service, packet,
                                                 sizeof(packet)) == H2_PAL_OK);
    assert_downlink_counters(service, 40u * (owner + 1u), 40u * (owner + 1u),
                             0u, 0u);
    assert(h2_gizclaw_test_downlink_frames(service) == 0u);
    h2_gizclaw_conversation_downlink_bos_internal(service, "reply-1");
    assert(h2_pal_mutex_lock(service->config.sync, service->mutex) ==
           H2_PAL_OK);
    service->audio_play = NULL;
    h2_atomic_store(&service->speech_request, NULL);
    assert(h2_pal_mutex_unlock(service->config.sync, service->mutex) ==
           H2_PAL_OK);
  }
  /* Nothing was queued while the Track was owned: the ring is empty. */
  for (unsigned i = 0u; i < 32u; ++i)
    assert(h2_gizclaw_service_media_write_opus(service, packet,
                                               sizeof(packet)) == H2_PAL_OK);
  assert_downlink_counters(service, 112u, 80u, 0u, 0u);
  assert(h2_gizclaw_service_media_write_opus(service, packet, sizeof(packet)) ==
         H2_PAL_ERR_WOULD_BLOCK);
  assert_downlink_counters(service, 113u, 80u, 0u, 1u);
  assert(h2_gizclaw_test_downlink_frames(service) == 32u);
  h2_gizclaw_conversation_downlink_interrupt_internal(service);
  assert_downlink_counters(service, 113u, 80u, 0u, 1u);
  assert(h2_gizclaw_service_media_write_opus(service, packet, sizeof(packet)) ==
         H2_PAL_OK);
  assert_downlink_counters(service, 114u, 80u, 1u, 1u);
  h2_gizclaw_conversation_downlink_bos_internal(service, "reply-2");
  assert(h2_gizclaw_service_media_write_opus(service, packet, sizeof(packet)) ==
         H2_PAL_OK);
  assert_downlink_counters(service, 115u, 80u, 1u, 1u);
  /* frames counts accepted packets over the downlink's life. */
  assert(h2_gizclaw_test_downlink_frames(service) == 33u);
  assert(h2_gizclaw_conversation_downlink_writes_internal(service) == 0u);
  h2_gizclaw_conversation_release(conversation);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static gzc_peer_event_t downstream_bos(int kind, const char* label,
                                       const char* stream_id) {
  gzc_peer_event_t event = {0};
  event.type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_BOS;
  event.payload.bos.kind = kind;
  snprintf(event.payload.bos.label, sizeof(event.payload.bos.label), "%s",
           label);
  snprintf(event.payload.bos.stream_id, sizeof(event.payload.bos.stream_id),
           "%s", stream_id);
  return event;
}

static gzc_peer_event_t downstream_eos(int kind, const char* label,
                                       const char* stream_id) {
  gzc_peer_event_t event = {0};
  event.type = gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_EOS;
  event.payload.eos.kind = kind;
  snprintf(event.payload.eos.label, sizeof(event.payload.eos.label), "%s",
           label);
  snprintf(event.payload.eos.stream_id, sizeof(event.payload.eos.stream_id),
           "%s", stream_id);
  return event;
}

/* An interrupt drops downstream audio until a downstream audio BOS; the
 * active stream's EOS closes the downlink again and an EOS of an earlier
 * stream does not. Text and transcript boundaries and our own input's are
 * not downstream audio. */
static void test_conversation_downlink_waits_for_bos(void) {
  const gzc_peer_event_t audio = downstream_bos(
      gizclaw_events_v1_StreamKind_STREAM_KIND_AUDIO, "assistant", "reply-2");
  const gzc_peer_event_t text = downstream_bos(
      gizclaw_events_v1_StreamKind_STREAM_KIND_TEXT, "transcript", "demo-1");
  const gzc_peer_event_t input = downstream_bos(
      gizclaw_events_v1_StreamKind_STREAM_KIND_AUDIO, "demo-home", "demo-2");
  assert(h2_gizclaw_conversation_downstream_audio_bos_internal(NULL, &audio));
  assert(!h2_gizclaw_conversation_downstream_audio_bos_internal(NULL, &text));
  assert(!h2_gizclaw_conversation_downstream_audio_bos_internal(NULL, &input));
  const gzc_peer_event_t audio_end = downstream_eos(
      gizclaw_events_v1_StreamKind_STREAM_KIND_AUDIO, "assistant", "reply-2");
  const gzc_peer_event_t text_end = downstream_eos(
      gizclaw_events_v1_StreamKind_STREAM_KIND_TEXT, "transcript", "demo-1");
  const gzc_peer_event_t input_end = downstream_eos(
      gizclaw_events_v1_StreamKind_STREAM_KIND_AUDIO, "demo-home", "demo-2");
  assert(
      h2_gizclaw_conversation_downstream_audio_eos_internal(NULL, &audio_end));
  assert(
      !h2_gizclaw_conversation_downstream_audio_eos_internal(NULL, &text_end));
  assert(
      !h2_gizclaw_conversation_downstream_audio_eos_internal(NULL, &input_end));
  assert(!h2_gizclaw_conversation_downstream_audio_eos_internal(NULL, &audio));
  assert(
      !h2_gizclaw_conversation_downstream_audio_bos_internal(NULL, &audio_end));

  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 2u);
  h2_gizclaw_conversation_t* conversation = NULL;
  assert(h2_gizclaw_conversation_create(
             service, (h2_gizclaw_str_t){"workspace", 9u}, NULL, NULL, NULL,
             &conversation) == H2_PAL_OK);
  const uint8_t packet[3] = {0xf8, 0xff, 0xfe};
  h2_gizclaw_conversation_downlink_interrupt_internal(service);
  /* Dropped, not queued: the 32-slot ring would refuse the 33rd packet. */
  for (unsigned i = 0u; i < 40u; ++i)
    assert(h2_gizclaw_service_media_write_opus(service, packet,
                                               sizeof(packet)) == H2_PAL_OK);
  assert_downlink_counters(service, 40u, 0u, 40u, 0u);
  assert(h2_gizclaw_test_downlink_frames(service) == 0u);
  h2_gizclaw_conversation_downlink_bos_internal(service, "reply-1");
  assert(h2_gizclaw_service_media_write_opus(service, packet, sizeof(packet)) ==
         H2_PAL_OK);
  assert_downlink_counters(service, 41u, 0u, 40u, 0u);
  /* A newer stream cuts the active one off and drops what it queued; the
   * earlier stream's late EOS is stale. The ring takes 32 again. */
  h2_gizclaw_conversation_downlink_bos_internal(service, "reply-2");
  h2_gizclaw_conversation_downlink_eos_internal(service, "reply-1");
  for (unsigned i = 0u; i < 32u; ++i)
    assert(h2_gizclaw_service_media_write_opus(service, packet,
                                               sizeof(packet)) == H2_PAL_OK);
  assert_downlink_counters(service, 73u, 0u, 40u, 0u);
  assert(h2_gizclaw_test_downlink_frames(service) == 33u);
  assert(h2_gizclaw_service_media_write_opus(service, packet, sizeof(packet)) ==
         H2_PAL_ERR_WOULD_BLOCK);
  assert_downlink_counters(service, 74u, 0u, 40u, 1u);
  /* The active stream's EOS closes the downlink but keeps what is queued:
   * the ring is still full, so a packet refused now is the gate's doing. */
  h2_gizclaw_conversation_downlink_eos_internal(service, "reply-2");
  assert(h2_gizclaw_service_media_write_opus(service, packet, sizeof(packet)) ==
         H2_PAL_OK);
  assert_downlink_counters(service, 75u, 0u, 41u, 1u);
  h2_gizclaw_conversation_downlink_bos_internal(service, "reply-3");
  assert(h2_gizclaw_service_media_write_opus(service, packet, sizeof(packet)) ==
         H2_PAL_ERR_WOULD_BLOCK);
  assert_downlink_counters(service, 76u, 0u, 41u, 2u);
  h2_gizclaw_conversation_downlink_interrupt_internal(service);
  assert_downlink_counters(service, 76u, 0u, 41u, 2u);
  h2_gizclaw_conversation_release(conversation);
  assert_downlink_counters(service, 76u, 0u, 41u, 2u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

typedef struct {
  h2_gizclaw_service_t* service;
  const h2_pal_sync_api_t* sync;
  pthread_t app_thread;
  unsigned completions;
} downlink_release_test_t;
static downlink_release_test_t* s_downlink_release;

static h2_pal_result_t downlink_release_connect(h2_gizclaw_client_t* client) {
  (void)h2_gizclaw_test_replace_event_stream(
      client, (gzc_event_stream_t*)s_downlink_release);
  return H2_PAL_OK;
}

static h2_pal_result_t downlink_release_poll(h2_gizclaw_client_t* client,
                                             int timeout) {
  (void)client;
  (void)timeout;
  h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
  return H2_PAL_ERR_WOULD_BLOCK;
}

/* Empty inputs send only control BOS/EOS. No downstream BOS is supplied. */
static int downlink_release_send(void* user, gzc_event_stream_t* stream,
                                 const gzc_peer_event_t* event) {
  assert(stream == (gzc_event_stream_t*)user);
  assert(event->type == gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_BOS ||
         event->type == gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_EOS);
  return GZC_OK;
}

static int downlink_release_read(void* user, gzc_event_stream_t* stream,
                                 int timeout, gzc_peer_event_t* event) {
  (void)user;
  (void)stream;
  (void)timeout;
  (void)event;
  return GZC_ERR_WOULD_BLOCK;
}

static void downlink_release_close(void* user, gzc_event_stream_t* stream) {
  (void)user;
  (void)stream;
}

static void downlink_release_complete(
    void* user, h2_gizclaw_conversation_t* conversation,
    const h2_gizclaw_operation_result_t* result) {
  (void)conversation;
  downlink_release_test_t* test = user;
  assert(pthread_equal(pthread_self(), test->app_thread));
  assert(result->result == H2_PAL_OK);
  ++test->completions;
}

static void downlink_release_wait(downlink_release_test_t* test,
                                  unsigned completions) {
  for (unsigned i = 0u; i < 2000u && test->completions < completions; ++i) {
    size_t dispatched = 0u;
    assert(h2_gizclaw_service_poll(test->service, 8u, &dispatched) ==
           H2_PAL_OK);
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
  }
  assert(test->completions == completions);
}

/* A press interrupts: the Track's unplayed PCM is dropped and so is every
 * packet until a downstream audio BOS. Releasing the press ends the input
 * without reopening the downlink; the reply opens it with its BOS. */
static void test_conversation_downlink_release_keeps_closed(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 4u);
  downlink_release_test_t test = {.service = service,
                                  .sync = service->config.sync,
                                  .app_thread = pthread_self()};
  s_downlink_release = &test;
  static const h2_gizclaw_service_client_ops_t ops = {
      .connect = downlink_release_connect, .poll = downlink_release_poll};
  h2_gizclaw_service_test_set_client_ops(&ops);
  h2_gizclaw_test_set_event_ops(downlink_release_send, downlink_release_read,
                                downlink_release_close, &test);
  static const h2_pal_http_api_t http = {0};
  static const h2_pal_crypto_api_t crypto = {0};
  static const h2_pal_webrtc_api_t webrtc = {0};
  service->client_config.http = &http;
  service->client_config.crypto = &crypto;
  service->client_config.webrtc = &webrtc;
  service->client_config.connect_timeout_ms = 1000;
  service->client_config.server_endpoint =
      (h2_gizclaw_str_t){"127.0.0.1:1", 11};
  service->client_config.private_key = (h2_gizclaw_str_t){"test-key", 8};
  service->config.client_config = &service->client_config;
  service->config.on_event = NULL;
  service->config.prepare = NULL;
  service->config.cleanup = NULL;
  service->config.terminal = NULL;
  const h2_gizclaw_pcm_track_config_t config = {
      .allocator = service->client_config.allocator,
      .uplink_capacity = 1024u,
      .downlink_capacity = 1024u};
  h2_gizclaw_track_t* track = NULL;
  assert(h2_gizclaw_pcm_track_create(&config, &track) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_audio_input_state_t input_state;
  assert(h2_gizclaw_service_audio_input_snapshot(NULL, &input_state) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_service_audio_input_snapshot(service, NULL) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_service_audio_input_snapshot(service, &input_state) ==
         H2_PAL_OK);
  assert(input_state.generation == 0u && !input_state.active &&
         !input_state.ready);
  h2_gizclaw_conversation_t* conversation = NULL;
  assert(h2_gizclaw_conversation_create(
             service, (h2_gizclaw_str_t){"workspace", 9u}, NULL,
             downlink_release_complete, &test, &conversation) == H2_PAL_OK);
  const uint8_t packet[3] = {0xf8, 0xff, 0xfe};
  const uint8_t stale_pcm[2] = {0x12, 0x34};
  uint8_t pcm[2];
  assert(h2_gizclaw_service_pcm_write_internal(service, stale_pcm,
                                               sizeof(stale_pcm)) == H2_PAL_OK);
  assert(h2_gizclaw_service_audio_start(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_audio_input_snapshot(service, &input_state) ==
         H2_PAL_OK);
  assert(input_state.generation == 1u && input_state.active &&
         !input_state.ready);
  assert(input_state.route == H2_GIZCLAW_AUDIO_INPUT_CONVERSATION);
  /* The press already dropped what the Track still held. */
  assert(h2_gizclaw_pcm_track_read(track, pcm, sizeof(pcm)) ==
         H2_PAL_ERR_WOULD_BLOCK);
  assert(h2_gizclaw_service_media_write_opus(service, packet, sizeof(packet)) ==
         H2_PAL_OK);
  assert(h2_gizclaw_test_downlink_frames(service) == 0u);
  assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_audio_input_snapshot(service, &input_state) ==
         H2_PAL_OK);
  assert(!input_state.active && !input_state.ready);
  assert(h2_gizclaw_service_media_write_opus(service, packet, sizeof(packet)) ==
         H2_PAL_OK);
  assert(h2_gizclaw_test_downlink_frames(service) == 0u);
  downlink_release_wait(&test, 1u);
  h2_gizclaw_conversation_downlink_bos_internal(service, "reply-1");
  assert(h2_gizclaw_service_media_write_opus(service, packet, sizeof(packet)) ==
         H2_PAL_OK);
  assert(h2_gizclaw_test_downlink_frames(service) == 1u);
  h2_gizclaw_conversation_release(conversation);
  assert(h2_gizclaw_service_audio_input_snapshot(service, &input_state) ==
         H2_PAL_OK);
  assert(!input_state.active && !input_state.ready);
  /* A fresh Conversation resets its own identity, but never the Service token.
   */
  assert(h2_gizclaw_conversation_create(
             service, (h2_gizclaw_str_t){"workspace", 9u}, NULL,
             downlink_release_complete, &test, &conversation) == H2_PAL_OK);
  assert(h2_gizclaw_service_audio_input_snapshot(service, &input_state) ==
         H2_PAL_OK);
  assert(!input_state.active && !input_state.ready);
  assert(h2_gizclaw_service_audio_start(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_audio_input_snapshot(service, &input_state) ==
         H2_PAL_OK);
  assert(input_state.generation == 2u && input_state.active &&
         !input_state.ready);
  assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
  downlink_release_wait(&test, 2u);
  h2_gizclaw_conversation_release(conversation);
  assert(h2_gizclaw_conversation_create(
             service, (h2_gizclaw_str_t){"workspace", 9u}, NULL,
             downlink_release_complete, &test, &conversation) == H2_PAL_OK);
  assert(h2_pal_mutex_lock(service->config.sync, service->audio_mutex) ==
         H2_PAL_OK);
  service->audio_input_generation = UINT64_MAX;
  assert(h2_pal_mutex_unlock(service->config.sync, service->audio_mutex) ==
         H2_PAL_OK);
  assert(h2_gizclaw_service_audio_start(service) == H2_PAL_ERR_NO_SPACE);
  assert(h2_gizclaw_service_audio_input_snapshot(service, &input_state) ==
         H2_PAL_OK);
  assert(input_state.generation == UINT64_MAX && !input_state.active &&
         !input_state.ready);
  h2_gizclaw_conversation_release(conversation);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_audio_input_snapshot(service, &input_state) ==
         H2_PAL_OK);
  assert(!input_state.active && !input_state.ready);
  assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_test_set_event_ops(NULL, NULL, NULL, NULL);
}

/* Between turns, with no request running and no application event sink, the
 * network loop still reads downstream events: after an interrupt a text BOS
 * keeps the downlink closed, the next audio BOS opens it. */
typedef struct {
  h2_atomic_int_t stage;
  h2_atomic_uint_t idle_reads;
} bos_drain_test_t;

static void bos_drain_test_atomics_init(bos_drain_test_t* value) {
  assert(h2_atomic_int_init(&value->stage, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->idle_reads, 0) == H2_ATOMIC_OK);
}

static bos_drain_test_t* s_bos_drain;

static h2_pal_result_t bos_drain_connect(h2_gizclaw_client_t* client) {
  (void)h2_gizclaw_test_replace_event_stream(client,
                                             (gzc_event_stream_t*)s_bos_drain);
  return H2_PAL_OK;
}

static h2_pal_result_t bos_drain_poll(h2_gizclaw_client_t* client,
                                      int timeout) {
  (void)client;
  (void)timeout;
  h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  return H2_PAL_ERR_WOULD_BLOCK;
}

static int bos_drain_read(void* user, gzc_event_stream_t* stream, int timeout,
                          gzc_peer_event_t* event) {
  bos_drain_test_t* test = user;
  (void)stream;
  (void)timeout;
  const int stage = h2_atomic_load(&test->stage);
  if (stage == 1 || stage == 3) {
    *event =
        stage == 1
            ? downstream_bos(gizclaw_events_v1_StreamKind_STREAM_KIND_TEXT,
                             "transcript", "demo-1")
            : downstream_bos(gizclaw_events_v1_StreamKind_STREAM_KIND_AUDIO,
                             "assistant", "reply-1");
    h2_atomic_store(&test->idle_reads, 0u);
    h2_atomic_store(&test->stage, stage + 1);
    return GZC_OK;
  }
  h2_atomic_fetch_add(&test->idle_reads, 1u);
  return GZC_ERR_WOULD_BLOCK;
}

/* The real client dispatch, reading the test Event stream. */
static h2_pal_result_t bos_drain_dispatch(h2_gizclaw_client_t* client) {
  return (h2_pal_result_t)h2_gizclaw_client_dispatch_event(client, 0, NULL,
                                                           NULL);
}

static void bos_drain_close(void* user, gzc_event_stream_t* stream) {
  (void)user;
  (void)stream;
}

static void bos_drain_wait_idle(bos_drain_test_t* test) {
  while (h2_atomic_load(&test->idle_reads) < 2u)
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
}

/* Arms the next stage and waits until the network loop read past it. */
static void bos_drain_step(bos_drain_test_t* test, int stage) {
  h2_atomic_store(&test->idle_reads, 0u);
  h2_atomic_store(&test->stage, stage);
  while (h2_atomic_load(&test->stage) != stage + 1)
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  bos_drain_wait_idle(test);
}

static void test_conversation_drains_events_between_turns(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 8u);
  bos_drain_test_t test = {0};
  bos_drain_test_atomics_init(&test);
  s_bos_drain = &test;
  static const h2_gizclaw_service_client_ops_t ops = {
      .connect = bos_drain_connect,
      .poll = bos_drain_poll,
      .dispatch_event = bos_drain_dispatch};
  h2_gizclaw_service_test_set_client_ops(&ops);
  h2_gizclaw_test_set_event_ops(NULL, bos_drain_read, bos_drain_close, &test);
  static const h2_pal_http_api_t http = {0};
  static const h2_pal_crypto_api_t crypto = {0};
  static const h2_pal_webrtc_api_t webrtc = {0};
  service->client_config.http = &http;
  service->client_config.crypto = &crypto;
  service->client_config.webrtc = &webrtc;
  service->client_config.connect_timeout_ms = 1000;
  service->client_config.server_endpoint =
      (h2_gizclaw_str_t){"127.0.0.1:1", 11};
  service->client_config.private_key = (h2_gizclaw_str_t){"test-key", 8};
  service->config.client_config = &service->client_config;
  service->config.on_event = NULL;
  service->config.prepare = NULL;
  service->config.cleanup = NULL;
  service->config.terminal = NULL;
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_conversation_t* conversation = NULL;
  assert(h2_gizclaw_conversation_create(
             service, (h2_gizclaw_str_t){"workspace", 9u}, NULL, NULL, NULL,
             &conversation) == H2_PAL_OK);
  bos_drain_wait_idle(&test);
  const uint8_t packet[3] = {0xf8, 0xff, 0xfe};
  h2_gizclaw_conversation_downlink_interrupt_internal(service);
  bos_drain_step(&test, 1);
  assert(h2_gizclaw_service_media_write_opus(service, packet, sizeof(packet)) ==
         H2_PAL_OK);
  assert(h2_gizclaw_test_downlink_frames(service) == 0u);
  bos_drain_step(&test, 3);
  assert(h2_gizclaw_service_media_write_opus(service, packet, sizeof(packet)) ==
         H2_PAL_OK);
  assert(h2_gizclaw_test_downlink_frames(service) == 1u);
  h2_gizclaw_conversation_release(conversation);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_test_set_event_ops(NULL, NULL, NULL, NULL);
  h2_gizclaw_service_test_set_client_ops(NULL);
  s_bos_drain = NULL;
}

static void assert_conversation_blocks_rpc_audio(
    h2_gizclaw_service_t* service) {
  void* route = h2_atomic_load(&service->media_request);
  assert(route != NULL);
  const h2_gizclaw_speech_transcribe_options_t asr = {
      .model_name = {"asr", 3}, .content_type = {"audio/pcm", 9}};
  const h2_gizclaw_speech_extract_options_t extract = {
      .asr_model_name = {"asr", 3},
      .extract_model_name = {"llm", 3},
      .content_type = {"audio/pcm", 9},
      .schema_json = {"{}", 2}};
  for (unsigned kind = 0; kind < 3; ++kind) {
    h2_gizclaw_req_t* request = NULL;
    h2_pal_result_t rc =
        kind == 0 ? h2_gizclaw_req_create_speech_transcribe(service, 100, &asr,
                                                            2000, &request)
        : kind == 1 ? h2_gizclaw_req_create_speech_extract(
                          service, 101, &extract, 2000, &request)
                    : h2_gizclaw_req_create_audio_play(
                          service, 102, (h2_gizclaw_str_t){"test", 4},
                          (h2_gizclaw_str_t){"history", 7}, 2000, &request);
    assert(rc == H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) ==
           H2_PAL_ERR_BUSY);
    assert(h2_gizclaw_req_wait(request, 0) == H2_PAL_ERR_INVALID_STATE);
    assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
    h2_gizclaw_req_release(request);
    assert(h2_atomic_load(&service->media_request) == route);
    assert(h2_atomic_load(&service->speech_request) == NULL);
    assert(h2_pal_mutex_lock(service->config.sync, service->mutex) ==
           H2_PAL_OK);
    assert(service->audio_play == NULL);
    assert(h2_pal_mutex_unlock(service->config.sync, service->mutex) ==
           H2_PAL_OK);
  }
}

typedef struct conversation_log_capture {
  h2_gizclaw_service_t* service;
  h2_atomic_bool_t control_error;
  h2_atomic_bool_t canceled_completion;
  h2_atomic_uint_t worker_errors;
  h2_atomic_bool_t invalid_pcm_read;
  h2_atomic_bool_t api_cancel_state;
} conversation_log_capture_t;

static void conversation_log_capture_atomics_init(
    conversation_log_capture_t* value) {
  assert(h2_atomic_bool_init(&value->control_error, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->canceled_completion, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&value->worker_errors, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->invalid_pcm_read, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->api_cancel_state, 0) == H2_ATOMIC_OK);
}

static int conversation_capture_log(void* user, h2_pal_log_level_t level,
                                    const char* scope, const char* message) {
  (void)scope;
  conversation_log_capture_t* capture = user;
  if (strstr(message, "stage=service_audio_") != NULL ||
      strstr(message, "stage=cancel_requested") != NULL ||
      strstr(message, "stage=completion_release") != NULL) {
    /* Reenter both owner locks from the application-provided Log PAL. */
    assert(h2_pal_mutex_lock(capture->service->config.sync,
                             capture->service->audio_mutex) == H2_PAL_OK);
    h2_gizclaw_time_sync_status_t status;
    assert(h2_gizclaw_service_get_time_sync_status(capture->service, &status) ==
           H2_PAL_OK);
    assert(h2_pal_mutex_unlock(capture->service->config.sync,
                               capture->service->audio_mutex) == H2_PAL_OK);
  }
  /* Downstream events are diagnostics only. */
  if (strstr(message, "event=peer_read ") != NULL ||
      (strstr(message, "stage=hook_dispatched") != NULL &&
       strstr(message, "rc=0 ") != NULL))
    assert(level == H2_PAL_LOG_DEBUG);
  if (strstr(message, "stage=completed") != NULL &&
      strstr(message, "rc=-10 detail=1") != NULL) {
    assert(level == H2_PAL_LOG_INFO);
    h2_atomic_store(&capture->canceled_completion, true);
  }
  if (strstr(message, "stage=audio_worker_failed") != NULL) {
    assert(level == H2_PAL_LOG_ERROR);
    assert(strstr(message, "identity=1 generation=1") != NULL);
    /* First fatal error only, and the Log PAL may inspect Service state. */
    h2_gizclaw_time_sync_status_t status;
    assert(h2_gizclaw_service_get_time_sync_status(capture->service, &status) ==
           H2_PAL_OK);
    h2_atomic_fetch_add(&capture->worker_errors, 1u);
    if (strstr(message, "phase=pcm_read rc=-1") != NULL) {
      assert(strstr(message, "committed=0 media_eos=0") != NULL);
      assert(strstr(message, "frames=0 bytes=100") != NULL);
      h2_atomic_store(&capture->invalid_pcm_read, true);
    }
  }
  if (strstr(message, "stage=cancel_state") != NULL &&
      strstr(message, "cancel_source=1") != NULL) {
    assert(level == H2_PAL_LOG_INFO);
    assert(strstr(message, "identity=1 generation=1") != NULL);
    h2_atomic_store(&capture->api_cancel_state, true);
  }
  /* Simulate an ERROR-only sink for control failures. */
  if (level != H2_PAL_LOG_ERROR) return H2_PAL_OK;
  if (strstr(message, "stage=service_audio_start") != NULL) {
    assert(strstr(message, "conversation=") != NULL);
    assert(strstr(message, "identity=1 generation=1 next=2 request=1") != NULL);
    assert(strstr(message, "input_ended=0 audio_ended=0") != NULL);
    h2_atomic_store(&capture->control_error, true);
  }
  return H2_PAL_OK;
}

/* Downstream audio is decoded after the request may already be complete. */
static void conversation_wait_written(conversation_test_t* test,
                                      size_t expected) {
  for (unsigned spins = 0u;
       spins < 2000u && h2_atomic_load(&test->written) < expected; ++spins)
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  assert(h2_atomic_load(&test->written) == expected);
}

/* The fake server counts a packet after the downlink accepted it, so the
 * decoder can write its PCM before the count moves. */
static void conversation_wait_packets(conversation_test_t* test,
                                      size_t expected) {
  for (unsigned spins = 0u;
       spins < 2000u &&
       h2_atomic_size_load(&test->packets, H2_ATOMIC_ACQUIRE) < expected;
       ++spins)
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  assert(h2_atomic_size_load(&test->packets, H2_ATOMIC_ACQUIRE) == expected);
}

static void conversation_read_owned(h2_gizclaw_track_t* track, uint8_t* out,
                                    size_t len) {
  h2_pal_result_t rc = H2_PAL_ERR_WOULD_BLOCK;
  for (unsigned spins = 0u; spins < 2000u && rc == H2_PAL_ERR_WOULD_BLOCK;
       ++spins) {
    rc = h2_gizclaw_pcm_track_read(track, out, len);
    if (rc == H2_PAL_ERR_WOULD_BLOCK)
      h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  assert(rc == H2_PAL_OK);
}

/* The Session owns the public text entry point; exercise the route directly. */
static h2_pal_result_t conversation_send_text(
    h2_gizclaw_conversation_t* conversation, h2_gizclaw_str_t text) {
  h2_gizclaw_audio_log_t logs = {0};
  return h2_gizclaw_conversation_send_text_internal(conversation, text, &logs);
}

static void test_conversation_public_audio_tasks(void) {
  for (unsigned mode = 0; mode < 29; ++mode) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_service(&env, 8);
    conversation_log_capture_t log_capture = {.service = service};
    conversation_log_capture_atomics_init(&log_capture);
    const h2_pal_log_vtable_t log_vtable = {.write = conversation_capture_log};
    const h2_pal_log_api_t log = {.user = &log_capture, .vtable = &log_vtable};
    service->client_config.log = &log;
    conversation_test_t test = {
        .service = service,
        .env = &env,
        .app_thread = pthread_self(),
        .mode = mode,
    };
    conversation_test_atomics_init(&test);
    h2_atomic_store(&test.playback_blocked, mode == 0);
    s_conversation = &test;
    static const h2_gizclaw_service_client_ops_t ops = {
        .connect = conversation_test_connect, .poll = conversation_test_poll};
    h2_gizclaw_service_test_set_client_ops(&ops);
    h2_gizclaw_test_set_event_ops(conversation_test_send,
                                  conversation_test_read_event,
                                  conversation_test_close_event, &test);
    h2_gizclaw_test_set_packet_read(conversation_test_read_packet, &test);
    static const h2_pal_http_api_t http = {0};
    static const h2_pal_crypto_api_t crypto = {0};
    static const h2_pal_webrtc_api_t webrtc = {0};
    service->client_config.http = &http;
    service->client_config.crypto = &crypto;
    service->client_config.webrtc = &webrtc;
    service->client_config.time = h2_desktop_platform_time_api();
    service->client_config.connect_timeout_ms = mode == 5 ? 20 : 1000;
    service->client_config.server_endpoint =
        (h2_gizclaw_str_t){"127.0.0.1:1", 11};
    service->client_config.private_key = (h2_gizclaw_str_t){"test-key", 8};
    service->config.client_config = &service->client_config;
    service->config.on_event = NULL;
    service->config.prepare = NULL;
    service->config.cleanup = NULL;
    service->config.terminal = NULL;
    const h2_pal_task_vtable_t task_vt = {.start = conversation_test_start_task,
                                          .join = conversation_test_join_task};
    const h2_pal_task_api_t task_api = {.user = &test, .vtable = &task_vt};
    service->config.task = &task_api;
    const h2_gizclaw_track_vtable_t track_vt = {
        .read = conversation_test_track_read,
        .write = conversation_test_track_write};
    h2_gizclaw_track_t track = {.user = &test, .vtable = &track_vt};
    h2_gizclaw_track_t* owned_track = NULL;
    if (mode == 17u || mode == 20u || mode == 28u) {
      const h2_gizclaw_pcm_track_config_t config = {
          .allocator = service->client_config.allocator,
          .uplink_capacity = 8192u,
          .downlink_capacity = 16384u};
      assert(h2_gizclaw_pcm_track_create(&config, &owned_track) == H2_PAL_OK);
      test.owned_track = owned_track;
    }
    if (mode == 17u || mode == 28u) {
      const uint8_t stale[2] = {0xff, 0xee};
      assert(h2_gizclaw_pcm_track_write(owned_track, stale, sizeof(stale)) ==
             H2_PAL_OK);
    }
    assert(h2_gizclaw_service_set_track(
               service, owned_track != NULL ? owned_track : &track) ==
           H2_PAL_OK);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    h2_gizclaw_conversation_t* conversation;
    assert(h2_gizclaw_conversation_create(
               service, (h2_gizclaw_str_t){"test", 4},
               mode == 3 || mode == 17 ? NULL : conversation_test_hook,
               conversation_test_complete, &test, &conversation) == H2_PAL_OK);
    assert(h2_gizclaw_service_audio_start(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_audio_start(service) == H2_PAL_ERR_INVALID_STATE);
    assert(
        conversation_send_text(conversation, (h2_gizclaw_str_t){"开始", 6u}) ==
        H2_PAL_ERR_BUSY);
    assert(h2_atomic_load(&log_capture.control_error));
    if (mode == 10) {
      for (unsigned i = 0; i < 8; ++i)
        assert(h2_gizclaw_service_post_internal(
                   service, conversation_test_filler, &test) == H2_PAL_OK);
      assert(h2_gizclaw_service_post_internal(service, conversation_test_filler,
                                              &test) == H2_PAL_ERR_WOULD_BLOCK);
    }
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 5);
    assert(h2_atomic_load(&test.captured) == 0 &&
           h2_atomic_load(&test.starts) == 5);
    if (mode == 17u) {
      uint8_t pcm[12u * 640u + 100u];
      for (size_t i = 0u; i < sizeof(pcm); ++i) pcm[i] = (uint8_t)(i % 127u);
      assert(h2_gizclaw_pcm_track_write(owned_track, pcm, sizeof(pcm)) ==
             H2_PAL_OK);
      assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
      const uint8_t later[2] = {0x32, 0x71};
      assert(h2_gizclaw_pcm_track_write(owned_track, later, sizeof(later)) ==
             H2_PAL_OK);
      assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
    }
    if (mode == 20u) {
      /* First burst: twelve whole frames echoed back as the first reply's
       * audio. The input stays open (realtime). */
      uint8_t pcm[12u * 640u];
      for (size_t i = 0u; i < sizeof(pcm); ++i) pcm[i] = (uint8_t)(i % 127u);
      assert(h2_gizclaw_pcm_track_write(owned_track, pcm, sizeof(pcm)) ==
             H2_PAL_OK);
    }
    if (mode == 28u) {
      /* No PCM in this window: neither stale nor post-END bytes count.
       * The server never replies; control EOS must still complete locally. */
      assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
      const uint8_t later[2] = {0x32, 0x71};
      assert(h2_gizclaw_pcm_track_write(owned_track, later, sizeof(later)) ==
             H2_PAL_OK);
    }
    h2_atomic_store(&test.connect_gate, true);
    if (mode == 26) {
      for (unsigned spins = 0; spins < 2000 && !h2_atomic_load(&test.bos);
           ++spins)
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
      assert(h2_atomic_load(&test.bos));
      assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
    }
    if (mode == 0) {
      for (unsigned spins = 0; spins < 2000 && !h2_atomic_load(&test.bos);
           ++spins)
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
      assert(h2_atomic_load(&test.bos));
      assert_conversation_blocks_rpc_audio(service);
    }
    if (mode >= 9 && mode <= 12) {
      unsigned spins = 0;
      while (!h2_atomic_load(&test.captured) && spins++ < 2000)
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
      assert(spins < 2000);
      assert(test.filler_callbacks == 0);
      conversation_test_probe(&test); /* No application poll has run yet. */
      /* Audio plays without notifying the app. */
      assert(conversation_test_notification_count(&test) ==
             (mode == 10 ? 8 : 0));
      if (mode == 9) {
        for (spins = 0;
             spins < 2000 && h2_atomic_load(&test.captured) != 12 * 640 + 100;
             ++spins)
          h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
        assert(h2_atomic_load(&test.captured) == 12 * 640 + 100);
        assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
        for (spins = 0; spins < 2000 && !h2_atomic_load(&test.eos); ++spins)
          h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
        assert(h2_atomic_load(&test.eos));
      }
      if (mode == 11) {
        assert(h2_gizclaw_conversation_cancel(conversation) == H2_PAL_OK);
        for (spins = 0;
             spins < 2000 && h2_atomic_load(&service->media_request) != NULL;
             ++spins)
          h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
        assert(h2_atomic_load(&service->media_request) == NULL);
      } else if (mode == 12) {
        assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
        assert(h2_atomic_load(&service->media_request) == NULL);
      }
    }
    bool input_ended = false;
    unsigned hook_settle = 0u;
    for (unsigned spins = 0; spins < 4000 && !h2_atomic_load(&test.done);
         ++spins) {
      if (mode == 21 && h2_atomic_load(&test.bos) && !input_ended) {
        assert(h2_atomic_load(&test.packets) == 0 &&
               !h2_atomic_load(&test.input_ack));
        assert(h2_gizclaw_conversation_cancel(conversation) == H2_PAL_OK);
        input_ended = true;
      }
      /* A realtime turn is over once its echoed audio has been heard. */
      if ((mode == 15 || mode == 16) &&
          h2_atomic_load(&test.written) >=
              (h2_atomic_load(&test.turns_done) + 1u) * 1280u)
        h2_atomic_fetch_add(&test.turns_done, 1u);
      if (mode == 15 && h2_atomic_load(&test.turns_done) == 1u &&
          h2_atomic_load(&test.captured) == 2560u && !input_ended) {
        assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
        input_ended = true;
      } else if (mode == 16 && h2_atomic_load(&test.turns_done) == 2u &&
                 !input_ended) {
        /* Both turns were heard. Hangup finishes without sending a normal
         * input end. */
        assert(!h2_atomic_load(&test.eos) && !h2_atomic_load(&test.done));
        conversation_test_probe(&test);
        assert(h2_gizclaw_conversation_cancel(conversation) == H2_PAL_OK);
        input_ended = true;
      } else if (mode == 1 && h2_atomic_load(&test.captured) > 0 &&
                 !input_ended) {
        assert(h2_gizclaw_conversation_cancel(conversation) == H2_PAL_OK);
        assert(h2_gizclaw_conversation_cancel(conversation) == H2_PAL_OK);
        h2_gizclaw_audio_input_state_t canceled;
        assert(h2_gizclaw_service_audio_input_snapshot(service, &canceled) ==
               H2_PAL_OK);
        assert(!canceled.active && !canceled.ready);
        input_ended = true;
      } else if ((mode == 0 || mode == 3 || mode == 4 ||
                  (mode >= 6 && mode <= 10) || mode == 19 || mode == 22 ||
                  mode == 24 || mode == 27) &&
                 h2_atomic_load(&test.captured) == 12 * 640 + 100 &&
                 !input_ended) {
        if (mode == 0) {
          h2_gizclaw_audio_input_state_t ready;
          assert(h2_gizclaw_service_audio_input_snapshot(service, &ready) ==
                 H2_PAL_OK);
          assert(ready.generation == 1u && ready.active && ready.ready);
          assert(ready.route == H2_GIZCLAW_AUDIO_INPUT_CONVERSATION);
        }
        assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
        assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
        input_ended = true;
      } else if (mode == 18 && h2_atomic_load(&test.captured) == 20u * 640u &&
                 !input_ended) {
        assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
        input_ended = true;
      } else if (mode == 20 && h2_atomic_load(&test.packets) >= 12u &&
                 !input_ended) {
        /* Twelve echoed packets are buffered or queued and nobody played
         * them; the release itself leaves the downlink as it is. */
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 20);
        assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
        input_ended = true;
      }
      /* Release the fake speaker after either encoded-ring backpressure or
       * input completion. Production downlink capacity may absorb this small
       * fixture completely; fixed-ring saturation is covered separately. */
      if (mode == 0 && (h2_atomic_load(&test.echo_blocked) || input_ended))
        h2_atomic_store(&test.playback_blocked, false);
      /* Mode 18: the app does not poll while twenty chunks decode. Every
       * chunk still reaches the speaker Track and none of it leaves a
       * notification for the app. */
      if (mode == 18 &&
          (h2_atomic_load(&test.written) < 20u * 640u || hook_settle++ < 50u)) {
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
        continue;
      }
      if (mode == 18 && hook_settle == 51u)
        assert(conversation_test_notification_count(&test) == 0u);
      size_t dispatched;
      assert(h2_gizclaw_service_poll(service, 32, &dispatched) == H2_PAL_OK);
      h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
    }
    assert(h2_atomic_load(&test.done));
    assert(test.result ==
           ((mode == 1 || mode == 2 || (mode >= 11 && mode <= 14) ||
             mode == 16 || mode == 21)
                ? H2_PAL_ERR_CLOSED
            : mode == 25              ? H2_PAL_ERR_INVALID_ARG
            : mode == 5               ? H2_PAL_ERR_TIMEOUT
            : mode == 8 || mode == 23 ? H2_PAL_ERR_IO
                                      : H2_PAL_OK));
    if (mode == 27) {
      /* Packets went up; the fake server may still be holding its echo. */
      assert(test.audio_bos_attempts == 4u && test.held_count > 0u);
      assert(h2_atomic_load(&test.audio_eos) && h2_atomic_load(&test.eos));
    }
    if (mode == 26 || mode == 28) {
      assert(test.sent_sequence == 2u && h2_atomic_load(&test.packets) == 0u);
      assert(h2_atomic_load(&test.eos) && !h2_atomic_load(&test.canceled));
      assert(!h2_atomic_load(&test.audio_bos) &&
             !h2_atomic_load(&test.input_ack));
    }
    if (mode == 28) {
      assert(test.reply_events == 0u);
      assert(h2_atomic_load(&test.written) == 0u);
    }
    if (mode == 25) {
      assert(h2_atomic_load(&log_capture.worker_errors) == 1u);
      assert(h2_atomic_load(&log_capture.invalid_pcm_read));
      /* Teardown emits cancellation EOS, not a committed input EOS. */
      assert(h2_atomic_load(&test.eos) && h2_atomic_load(&test.canceled));
    }
    if (mode == 21) assert(h2_atomic_load(&log_capture.api_cancel_state));
    assert(test.event_close_count == (mode == 12 || mode == 14 ? 1u : 0u));
    assert(service->stopping == (mode == 12 || mode == 14));
    assert(h2_atomic_load(&service->media_request) == NULL);
    if (mode == 16) {
      assert(h2_atomic_load(&test.canceled));
      conversation_test_probe(&test); /* Hangup leaves the Peer usable. */
    }
    if (mode == 17u) {
      /* Completion waits for nothing downstream. The echoed audio lands in
       * the Track; the later mic sample did not enter this request. */
      conversation_read_owned(owned_track, test.output, 13u * 640u);
      conversation_wait_packets(&test, 13u);
      assert(h2_atomic_load(&test.written) == 0u);
      test.write_offset = 13u * 640u;
      h2_atomic_store(&test.written, test.write_offset);
      uint8_t remaining[2];
      size_t len = 0u;
      assert(h2_gizclaw_service_pcm_read_internal(service, remaining, 2u,
                                                  &len) == H2_PAL_OK);
      assert(len == 2u && remaining[0] == 0x32 && remaining[1] == 0x71);
      assert(h2_gizclaw_pcm_track_read(owned_track, remaining, 2u) ==
             H2_PAL_ERR_WOULD_BLOCK);
    }
    if (mode == 15 || mode == 16) {
      conversation_wait_written(&test, 2560u);
      conversation_wait_packets(&test, 4u);
      /* Mode 15's second turn plays after its generation completed, so
       * only the hung-up realtime call counted both turns in the loop. */
      assert(mode == 15 || h2_atomic_load(&test.turns_done) == 2u);
      assert(test.bos_attempts == 1u);
    }
    if (mode == 0 || mode == 3 || mode == 4 || mode == 6 || mode == 7 ||
        mode == 9 || mode == 10 || mode == 22 || mode == 24) {
      conversation_wait_written(&test, 13u * 640u);
      conversation_wait_packets(&test, 13u);
      size_t nonzero = 0;
      for (size_t i = 0; i < test.write_offset; ++i)
        nonzero += test.output[i] != 0;
      assert(nonzero > 0);
    }
    if (mode == 24)
      assert(test.ack_reads == 4 && h2_atomic_load(&test.eos) &&
             !h2_atomic_load(&test.canceled));
    if (mode == 4)
      assert(test.bos_attempts == 4 && test.eos_attempts == 4 &&
             h2_atomic_load(&test.small_buffer_rejected));
    if (mode == 6) assert(test.reply_events == 1u);
    if (mode == 5)
      assert(test.bos_attempts == 1 && test.ack_reads > 0 &&
             h2_atomic_load(&test.packets) == 0 &&
             !h2_atomic_load(&test.input_ack) && h2_atomic_load(&test.bos) &&
             h2_atomic_load(&test.eos));
    if (mode == 0) assert(test.bos_attempts == 1 && test.ack_reads == 9);
    if (mode == 22)
      assert(test.bos_attempts == 1 && test.ack_reads == 2 &&
             test.reply_text_ends == 1 && h2_atomic_load(&test.input_ack));
    if (mode == 23)
      assert(test.ack_reads == 2 && h2_atomic_load(&test.input_ack) &&
             test.pending_len == 0 && h2_atomic_load(&test.packets) == 0);
    if (mode == 21)
      assert(test.bos_attempts == 1 && h2_atomic_load(&test.packets) == 0 &&
             !h2_atomic_load(&test.input_ack) &&
             h2_atomic_load(&test.canceled));
    if (mode == 10) assert(test.filler_callbacks == 8);
    if (mode == 18) {
      /* Every chunk reached the speaker Track with no app poll in between;
       * decoding never waited on the app, and the app saw the reply start
       * once. */
      conversation_wait_packets(&test, 20u);
      assert(h2_atomic_load(&test.written) == 20u * 640u);
      assert(test.result == H2_PAL_OK);
    }
    if (mode == 19) {
      /* One loss marker between the first and second packet: the decoder
       * concealed it as one 20 ms frame, every later packet still played,
       * and the conversation completed normally instead of failing. */
      conversation_wait_written(&test, 14u * 640u);
      conversation_wait_packets(&test, 13u);
      assert(test.loss_markers == 1u);
      assert(test.result == H2_PAL_OK);
    }
    if (mode == 20) {
      /* Turn two's BOS cut turn one off and dropped its unplayed first
       * burst; turn one's late EOS is stale; the server's audio after the
       * request completed plays, and nothing else is in the Track. */
      assert(test.result == H2_PAL_OK && h2_atomic_load(&test.packets) == 12u);
      conversation_read_owned(owned_track, test.output, 4u * 640u);
      for (unsigned spins = 0u; spins < 2000u && test.server_packets < 4u;
           ++spins)
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
      h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 20);
      assert(h2_gizclaw_pcm_track_read(owned_track, test.output, 2u) ==
             H2_PAL_ERR_WOULD_BLOCK);
    }
    assert(conversation_test_notification_count(&test) == 0);
    /* Capture stops with the generation; downstream audio may keep
     * playing after it, by design. */
    size_t captured = h2_atomic_load(&test.captured);
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 5);
    assert(captured == h2_atomic_load(&test.captured));
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
    h2_gizclaw_conversation_release(conversation);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    assert(h2_gizclaw_pcm_track_destroy(&owned_track) == H2_PAL_OK);
    /* The HTTP API here has no transport, so the pre-connect calibration
     * reports UNSUPPORTED and no background time task is started. */
    assert(h2_atomic_load(&test.starts) == 5 &&
           h2_atomic_load(&test.joins) == 5);
    assert(test.event_close_count == 1);
    if (mode == 21) assert(h2_atomic_load(&log_capture.canceled_completion));
    h2_gizclaw_test_set_event_ops(NULL, NULL, NULL, NULL);
    h2_gizclaw_test_set_packet_read(NULL, NULL);
  }
}

static h2_gizclaw_pcm_capture_snapshot_t capture_snapshot(
    h2_gizclaw_track_t* track, h2_gizclaw_pcm_capture_id_t id) {
  h2_gizclaw_pcm_capture_snapshot_t snapshot;
  assert(h2_gizclaw_pcm_capture_snapshot(track, id, &snapshot) == H2_PAL_OK);
  return snapshot;
}

static void capture_pcm(h2_gizclaw_track_t* track,
                        h2_gizclaw_pcm_capture_id_t id, const uint8_t* pcm,
                        size_t len) {
  assert(h2_gizclaw_pcm_capture_frame_acquire(track, id) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_capture_frame_submit(track, id, pcm, len, H2_PAL_OK) ==
         H2_PAL_OK);
}

/* Fault only the selected control caller. Workers retain the real PAL, so a
 * paced PCM access cannot consume the adoption/completion failure. */
typedef struct capture_control_fault {
  h2_gizclaw_service_t* service;
  const h2_pal_sync_api_t* original;
  h2_pal_mutex_t* fail_mutex;
  h2_pal_mutex_t* input_mutex;
  h2_pal_mutex_t* track_mutex;
  unsigned failures, input_destroys, completions, detach_unlocks;
  h2_pal_result_t lock_error;
  pthread_mutex_t gate;
  pthread_cond_t progress;
  bool control_entered, resume_control;
  h2_pal_result_t control_result;
} capture_control_fault_t;
static capture_control_fault_t* s_capture_control_fault;
static _Thread_local unsigned capture_control_fail_after;
static _Thread_local bool capture_control_task;
static _Thread_local bool capture_detach_task;

static h2_pal_result_t capture_control_create_mutex(
    void* user, const h2_pal_mutex_config_t* config, h2_pal_mutex_t** out) {
  capture_control_fault_t* fault = s_capture_control_fault;
  h2_pal_result_t rc = fault->original->vtable->create_mutex(user, config, out);
  if (rc == H2_PAL_OK && config->name != NULL &&
      strcmp(config->name, "$gizclaw/conversation-input") == 0)
    fault->input_mutex = *out;
  if (rc == H2_PAL_OK && config->name != NULL &&
      strcmp(config->name, "pcm_capture") == 0)
    fault->track_mutex = *out;
  return rc;
}

static h2_pal_result_t capture_control_destroy_mutex(void* user,
                                                     h2_pal_mutex_t* mutex) {
  capture_control_fault_t* fault = s_capture_control_fault;
  if (mutex == fault->input_mutex) ++fault->input_destroys;
  return fault->original->vtable->destroy_mutex(user, mutex);
}

static h2_pal_result_t capture_control_lock(void* user, h2_pal_mutex_t* mutex) {
  capture_control_fault_t* fault = s_capture_control_fault;
  if (capture_control_fail_after != 0u && mutex == fault->fail_mutex &&
      --capture_control_fail_after == 0u) {
    ++fault->failures;
    return fault->lock_error == H2_PAL_OK ? H2_PAL_ERR_IO : fault->lock_error;
  }
  if (capture_control_task && mutex == fault->input_mutex) {
    assert(pthread_mutex_lock(&fault->gate) == 0);
    fault->control_entered = true;
    assert(pthread_cond_broadcast(&fault->progress) == 0);
    while (!fault->resume_control)
      assert(pthread_cond_wait(&fault->progress, &fault->gate) == 0);
    assert(pthread_mutex_unlock(&fault->gate) == 0);
  }
  return fault->original->vtable->lock_mutex(user, mutex);
}

static h2_pal_result_t capture_detach_unlock(void* user,
                                             h2_pal_mutex_t* mutex) {
  capture_control_fault_t* fault = s_capture_control_fault;
  const h2_pal_result_t rc = fault->original->vtable->unlock_mutex(user, mutex);
  if (capture_detach_task && mutex == fault->track_mutex &&
      ++fault->detach_unlocks == 2u) {
    assert(pthread_mutex_lock(&fault->gate) == 0);
    fault->control_entered = true;
    assert(pthread_cond_broadcast(&fault->progress) == 0);
    while (!fault->resume_control)
      assert(pthread_cond_wait(&fault->progress, &fault->gate) == 0);
    assert(pthread_mutex_unlock(&fault->gate) == 0);
  }
  return rc;
}

static void* capture_detach_entry(void* user) {
  capture_control_fault_t* fault = user;
  capture_detach_task = true;
  fault->control_result = h2_gizclaw_service_unset_track(
      fault->service, h2_atomic_load(&fault->service->pcm_track));
  capture_detach_task = false;
  return NULL;
}

static void test_capture_begin_during_detach(void) {
  test_env_t first_env, second_env;
  h2_gizclaw_service_t* first = create_service(&first_env, 4u);
  h2_gizclaw_service_t* second = create_service(&second_env, 4u);
  capture_control_fault_t fault = {.service = first,
                                   .original = first->config.sync};
  assert(pthread_mutex_init(&fault.gate, NULL) == 0);
  assert(pthread_cond_init(&fault.progress, NULL) == 0);
  h2_pal_sync_vtable_t vtable = *fault.original->vtable;
  vtable.create_mutex = capture_control_create_mutex;
  vtable.unlock_mutex = capture_detach_unlock;
  const h2_pal_sync_api_t sync = {.user = fault.original->user,
                                  .vtable = &vtable};
  first->config.sync = &sync;
  s_capture_control_fault = &fault;
  const h2_gizclaw_pcm_track_config_t config = {
      .allocator = first->client_config.allocator, .sync = &sync};
  h2_gizclaw_track_t* track = NULL;
  assert(h2_gizclaw_pcm_track_create(&config, &track) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(first, track) == H2_PAL_OK);
  const uint8_t pcm[6] = {1, 2, 3, 4, 5, 6};
  assert(h2_gizclaw_service_pcm_write_internal(first, pcm, sizeof(pcm)) ==
         H2_PAL_OK);
  pthread_t task;
  assert(pthread_create(&task, NULL, capture_detach_entry, &fault) == 0);
  assert(pthread_mutex_lock(&fault.gate) == 0);
  while (!fault.control_entered)
    assert(pthread_cond_wait(&fault.progress, &fault.gate) == 0);
  assert(pthread_mutex_unlock(&fault.gate) == 0);
  /* The final detach critical section has released its lock. A new standalone
   * capture must see no borrowed counter even before unset returns. */
  h2_gizclaw_pcm_capture_id_t id;
  assert(h2_gizclaw_pcm_capture_begin(track, &id) == H2_PAL_OK);
  capture_pcm(track, id, pcm, 2u);
  assert(h2_gizclaw_pcm_capture_end(track, id) == H2_PAL_OK);
  assert(pthread_mutex_lock(&fault.gate) == 0);
  fault.resume_control = true;
  assert(pthread_cond_broadcast(&fault.progress) == 0);
  assert(pthread_mutex_unlock(&fault.gate) == 0);
  assert(pthread_join(task, NULL) == 0);
  assert(fault.control_result == H2_PAL_OK && fault.detach_unlocks == 2u);
  assert(h2_gizclaw_service_stop(first) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(first) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(second, track) == H2_PAL_OK);
  h2_gizclaw_pcm_input_t input = {0};
  assert(h2_gizclaw_service_pcm_adopt_internal(second, &input, track, id) ==
         H2_PAL_OK);
  assert(h2_gizclaw_pcm_input_prepare(&input, track) == H2_PAL_OK);
  assert(input.ended && !input.empty && input.end_downlink_write_index == 0u);
  h2_gizclaw_pcm_input_deinit(&input);
  assert(h2_gizclaw_service_unset_track(second, track) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(second) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(second) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
  s_capture_control_fault = NULL;
  assert(pthread_cond_destroy(&fault.progress) == 0);
  assert(pthread_mutex_destroy(&fault.gate) == 0);
}

static void test_frozen_capture_keeps_service_binding(void) {
  test_env_t first_env, second_env;
  h2_gizclaw_service_t* first = create_service(&first_env, 4u);
  h2_gizclaw_service_t* second = create_service(&second_env, 4u);
  capture_control_fault_t fault = {.service = first,
                                   .original = first->config.sync};
  h2_pal_sync_vtable_t vtable = *fault.original->vtable;
  vtable.create_mutex = capture_control_create_mutex;
  vtable.lock_mutex = capture_control_lock;
  const h2_pal_sync_api_t sync = {.user = fault.original->user,
                                  .vtable = &vtable};
  first->config.sync = &sync;
  s_capture_control_fault = &fault;
  const h2_gizclaw_pcm_track_config_t config = {
      .allocator = first->client_config.allocator, .sync = &sync};
  h2_gizclaw_track_t* track = NULL;
  assert(h2_gizclaw_pcm_track_create(&config, &track) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(first, track) == H2_PAL_OK);
  const uint8_t pcm[6] = {1, 2, 3, 4, 5, 6};
  assert(h2_gizclaw_service_pcm_write_internal(first, pcm, sizeof(pcm)) ==
         H2_PAL_OK);
  h2_gizclaw_pcm_capture_id_t id;
  assert(h2_gizclaw_pcm_capture_begin(track, &id) == H2_PAL_OK);
  capture_pcm(track, id, pcm, 2u);
  assert(h2_gizclaw_pcm_capture_end(track, id) == H2_PAL_OK);
  assert(h2_gizclaw_service_unset_track(first, track) == H2_PAL_ERR_BUSY);
  assert(h2_gizclaw_service_set_track(second, track) == H2_PAL_ERR_BUSY);
  assert(h2_gizclaw_service_stop(first) == H2_PAL_OK);
  fault.fail_mutex = fault.track_mutex;
  capture_control_fail_after = 1u;
  assert(h2_gizclaw_service_deinit(first) == H2_PAL_ERR_IO);
  assert(h2_atomic_load(&first->pcm_track) == track);
  assert(h2_gizclaw_service_deinit(first) == H2_PAL_ERR_BUSY);
  assert(h2_gizclaw_service_pcm_downlink_writes_internal(first) == sizeof(pcm));
  assert(h2_gizclaw_pcm_capture_discard(track, id) == H2_PAL_OK);
  assert(h2_gizclaw_service_unset_track(first, track) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(first) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(second, track) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_capture_begin(track, &id) == H2_PAL_OK);
  capture_pcm(track, id, pcm, 2u);
  assert(h2_gizclaw_pcm_capture_end(track, id) == H2_PAL_OK);
  h2_gizclaw_pcm_input_t input = {0};
  assert(h2_gizclaw_service_pcm_adopt_internal(second, &input, track, id) ==
         H2_PAL_OK);
  assert(h2_gizclaw_pcm_input_prepare(&input, track) == H2_PAL_OK);
  assert(input.ended && !input.empty && input.end_downlink_write_index == 0u);
  h2_gizclaw_pcm_input_deinit(&input);
  assert(h2_gizclaw_service_unset_track(second, track) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(second) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(second) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
  s_capture_control_fault = NULL;
}

static void test_pcm_activity_survives_track_replacement(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 4u);
  h2_gizclaw_track_t *first = NULL, *second = NULL;
  const h2_gizclaw_pcm_track_config_t config = {
      .allocator = service->client_config.allocator,
      .sync = service->config.sync,
      .uplink_capacity = 32u,
      .downlink_capacity = 32u};
  assert(h2_gizclaw_pcm_track_create(&config, &first) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_create(&config, &second) == H2_PAL_OK);
  const uint8_t pcm[6] = {1, 2, 3, 4, 5, 6};
  /* Local ring offsets deliberately differ from the Service counter. */
  assert(first->vtable->write(first->user, pcm, 4u) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(service, first) == H2_PAL_OK);
  assert(h2_gizclaw_service_pcm_write_internal(service, pcm, sizeof(pcm)) ==
         H2_PAL_OK);
  h2_gizclaw_pcm_capture_id_t id;
  assert(h2_gizclaw_pcm_capture_begin(first, &id) == H2_PAL_OK);
  capture_pcm(first, id, pcm, 2u);
  assert(h2_gizclaw_pcm_capture_end(first, id) == H2_PAL_OK);
  h2_gizclaw_pcm_input_t input = {0};
  assert(h2_gizclaw_service_pcm_adopt_internal(service, &input, first, id) ==
         H2_PAL_OK);
  assert(h2_gizclaw_pcm_input_prepare(&input, first) == H2_PAL_OK);
  assert(input.ended && input.end_downlink_write_index == sizeof(pcm));
  const size_t end_mark = input.end_downlink_write_index;
  h2_gizclaw_pcm_input_deinit(&input);
  assert(h2_gizclaw_service_unset_track(service, first) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_destroy(&first) == H2_PAL_OK);
  assert(h2_gizclaw_service_pcm_downlink_writes_internal(service) == end_mark);

  /* Freeze before binding, then retain audio accepted after the new binding
   * even if adoption is delayed. Neither local ring origin is comparable. */
  assert(second->vtable->write(second->user, pcm, 2u) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_capture_begin(second, &id) == H2_PAL_OK);
  capture_pcm(second, id, pcm, 2u);
  assert(h2_gizclaw_pcm_capture_end(second, id) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(service, second) == H2_PAL_OK);
  assert(h2_gizclaw_service_pcm_downlink_writes_internal(service) == end_mark);

  capture_control_fault_t fault = {.service = service,
                                   .original = service->config.sync,
                                   .fail_mutex = service->mutex};
  h2_pal_sync_vtable_t sync_vtable = *fault.original->vtable;
  sync_vtable.lock_mutex = capture_control_lock;
  const h2_pal_sync_api_t sync = {.user = fault.original->user,
                                  .vtable = &sync_vtable};
  s_capture_control_fault = &fault;
  service->config.sync = &sync;
  capture_control_fail_after = 1u;
  assert(h2_gizclaw_service_pcm_downlink_writes_internal(service) == end_mark);
  assert(capture_control_fail_after == 1u && fault.failures == 0u);
  assert(h2_pal_mutex_lock(&sync, service->mutex) == H2_PAL_ERR_IO);
  service->config.sync = fault.original;
  s_capture_control_fault = NULL;

  assert(h2_gizclaw_service_pcm_write_internal(service, pcm, 2u) == H2_PAL_OK);
  assert(h2_gizclaw_service_pcm_downlink_writes_internal(service) ==
         end_mark + 2u);
  assert(h2_gizclaw_service_pcm_adopt_internal(service, &input, second, id) ==
         H2_PAL_OK);
  assert(h2_gizclaw_pcm_input_prepare(&input, second) == H2_PAL_OK);
  assert(input.ended && input.end_downlink_write_index == end_mark);
  h2_gizclaw_pcm_input_deinit(&input);
  assert(h2_gizclaw_service_unset_track(service, second) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_destroy(&second) == H2_PAL_OK);
  assert(h2_gizclaw_service_pcm_downlink_writes_internal(service) ==
         end_mark + 2u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_speech_adopt_preserves_service_lock_error(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 4u);
  h2_atomic_store(&env.event_emitted, true);
  capture_control_fault_t fault = {.service = service,
                                   .original = service->config.sync,
                                   .fail_mutex = service->mutex};
  h2_pal_sync_vtable_t sync_vtable = *fault.original->vtable;
  sync_vtable.lock_mutex = capture_control_lock;
  const h2_pal_sync_api_t sync = {.user = fault.original->user,
                                  .vtable = &sync_vtable};
  s_capture_control_fault = &fault;
  service->config.sync = &sync;
  h2_gizclaw_track_t* track = NULL;
  const h2_gizclaw_pcm_track_config_t config = {
      .allocator = service->client_config.allocator,
      .sync = &sync,
      .uplink_capacity = 2048u};
  assert(h2_gizclaw_pcm_track_create(&config, &track) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
  uint8_t pcm[1346];
  for (size_t i = 0u; i < sizeof(pcm); ++i) pcm[i] = (uint8_t)(i * 13u);
  h2_gizclaw_pcm_capture_id_t id = 0u;
  assert(h2_gizclaw_pcm_capture_begin(track, &id) == H2_PAL_OK);
  capture_pcm(track, id, pcm, sizeof(pcm));
  assert(h2_gizclaw_pcm_capture_end(track, id) == H2_PAL_OK);
  speech_wire_test_t wire = {.service = service, .app_thread = pthread_self()};
  speech_wire_test_atomics_init(&wire);
  h2_atomic_store(&wire.captured_bytes, sizeof(pcm));
  s_speech = &wire;
  h2_gizclaw_async_rpc_test_set_ops(&speech_test_ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  const h2_gizclaw_speech_transcribe_options_t options = {
      .model_name = {"asr", 3u}, .content_type = {"audio/pcm", 9u}};
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_speech_transcribe(service, 11002u, &options,
                                                 2000u, &request) == H2_PAL_OK);
  assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  /* Route selection takes and releases the first Service lock. Fail only the
   * second acquisition, inside pcm_track_acquire, after Speech's input lock. */
  capture_control_fail_after = 2u;
  assert(h2_gizclaw_service_audio_adopt(service, track, id) == H2_PAL_ERR_IO);
  assert(capture_control_fail_after == 0u && fault.failures == 1u);
  h2_gizclaw_pcm_capture_snapshot_t snapshot = capture_snapshot(track, id);
  assert(snapshot.state == H2_GIZCLAW_PCM_CAPTURE_FROZEN && !snapshot.adopted &&
         !snapshot.consumer_busy && snapshot.pending_bytes == sizeof(pcm) &&
         snapshot.captured_bytes == sizeof(pcm));
  h2_gizclaw_audio_input_state_t input = {0};
  assert(h2_gizclaw_service_audio_input_snapshot(service, &input) == H2_PAL_OK);
  assert(!input.active && input.generation == 0u);
  assert(h2_gizclaw_service_audio_adopt(service, track, id) == H2_PAL_OK);
  h2_atomic_store(&wire.audio_started, true);
  assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
  wait_for_count(&wire.destroys, 1u);
  assert(wire.finished && wire.finishes == 3u && wire.bytes_len == sizeof(pcm));
  assert(memcmp(wire.bytes, pcm, sizeof(pcm)) == 0);
  h2_gizclaw_req_release(request);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  snapshot = capture_snapshot(track, id);
  assert(snapshot.state == H2_GIZCLAW_PCM_CAPTURE_DONE &&
         !snapshot.consumer_busy && snapshot.pending_bytes == 0u);
  assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
  h2_gizclaw_async_rpc_test_set_ops(NULL);
  s_speech = NULL;
  s_capture_control_fault = NULL;
}

static void capture_conversation_transport(conversation_test_t* test) {
  h2_gizclaw_service_t* service = test->service;
  s_conversation = test;
  h2_atomic_store(&test->env->event_emitted, true);
  static const h2_gizclaw_service_client_ops_t ops = {
      .connect = conversation_test_connect, .poll = conversation_test_poll};
  h2_gizclaw_service_test_set_client_ops(&ops);
  h2_gizclaw_test_set_event_ops(conversation_test_send,
                                conversation_test_read_event,
                                conversation_test_close_event, test);
  h2_gizclaw_test_set_packet_read(conversation_test_read_packet, test);
  static const h2_pal_http_api_t http = {0};
  static const h2_pal_crypto_api_t crypto = {0};
  static const h2_pal_webrtc_api_t webrtc = {0};
  service->client_config.http = &http;
  service->client_config.crypto = &crypto;
  service->client_config.webrtc = &webrtc;
  service->client_config.connect_timeout_ms = 1000;
  service->client_config.server_endpoint =
      (h2_gizclaw_str_t){"127.0.0.1:1", 11};
  service->client_config.private_key = (h2_gizclaw_str_t){"test-key", 8};
  service->config.client_config = &service->client_config;
  service->config.on_event = NULL;
  service->config.prepare = NULL;
  service->config.cleanup = NULL;
  service->config.terminal = NULL;
}

static void test_session_rejects_admitted_speech_input(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 8u);
  conversation_test_t test = {
      .service = service, .env = &env, .app_thread = pthread_self()};
  conversation_test_atomics_init(&test);
  h2_atomic_store(&test.connect_gate, true);
  capture_conversation_transport(&test);
  h2_gizclaw_track_t* track = NULL;
  const h2_gizclaw_pcm_track_config_t track_config = {
      .allocator = service->client_config.allocator,
      .sync = service->config.sync,
      .uplink_capacity = 2048u};
  assert(h2_gizclaw_pcm_track_create(&track_config, &track) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
  static const h2_gizclaw_async_rpc_ops_t ops = {
      .start = fence_flow_start,
      .result = workspace_test_result,
      .cancel = workspace_test_destroy,
      .destroy = fence_flow_destroy};
  memset(&fence_flow, 0, sizeof(fence_flow));
  fence_flow.client_service = service;
  h2_gizclaw_async_rpc_test_set_ops(&ops);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  static const h2_gizclaw_str_t tags[] = {{"a", 1u}};
  const h2_gizclaw_session_config_t config = {
      .service = service,
      .mem = service->client_config.allocator,
      .sync = service->config.sync,
      .time = service->client_config.time,
      .tags = tags,
      .tag_count = 1u,
      .max_workflows = 1u,
      .catalog_bytes = 4096u};
  assert(h2_gizclaw_session_create(&config, &fence_flow.session) == H2_PAL_OK);
  assert(h2_gizclaw_session_register(fence_flow.session, "token", 1000u) ==
         H2_PAL_OK);
  const h2_gizclaw_workspace_parameters_patch_t patch = {
      .has_input = true, .input = H2_GIZCLAW_WORKSPACE_INPUT_PUSH_TO_TALK};
  const h2_gizclaw_session_selection_t selection = {
      .workflow_name = "chat", .workspace_name = "ws", .parameters = &patch};
  assert(h2_gizclaw_session_select(fence_flow.session, &selection, 1000u) ==
         H2_PAL_OK);
  h2_gizclaw_conversation_t* conversation = NULL;
  assert(h2_gizclaw_session_conversation_create(
             fence_flow.session, &selection, 1000u, NULL,
             conversation_test_complete, &test, &conversation) == H2_PAL_OK);
  h2_gizclaw_session_state_t before = {0}, after = {0};
  assert(h2_gizclaw_session_snapshot(fence_flow.session, &before) == H2_PAL_OK);
  assert(before.workspace == H2_GIZCLAW_SESSION_READY &&
         before.conversation == H2_GIZCLAW_SESSION_CONVERSATION_IDLE &&
         !before.conversation_input_open && !before.can_start &&
         before.blocking_reason == H2_GIZCLAW_SESSION_BLOCK_CONVERSATION);
  uint8_t pcm[1346];
  for (size_t i = 0u; i < sizeof(pcm); ++i) pcm[i] = (uint8_t)(i * 7u);
  h2_gizclaw_pcm_capture_id_t id = 0u;
  assert(h2_gizclaw_pcm_capture_begin(track, &id) == H2_PAL_OK);
  capture_pcm(track, id, pcm, sizeof(pcm));
  assert(h2_gizclaw_pcm_capture_end(track, id) == H2_PAL_OK);
  speech_wire_test_t wire = {.service = service, .app_thread = pthread_self()};
  speech_wire_test_atomics_init(&wire);
  s_speech = &wire;
  h2_gizclaw_async_rpc_test_set_ops(&speech_test_ops);
  const h2_gizclaw_speech_transcribe_options_t options = {
      .model_name = {"asr", 3u}, .content_type = {"audio/pcm", 9u}};
  h2_gizclaw_req_t* speech = NULL;
  wire.real_client = true;
  assert(h2_gizclaw_req_create_speech_transcribe(service, 11003u, &options,
                                                 2000u, &speech) == H2_PAL_OK);
  assert(h2_gizclaw_req_do(speech, NULL, NULL, NULL, NULL) == H2_PAL_OK);
  wait_for_count(&wire.starts, 3u);
  assert(h2_gizclaw_session_audio_adopt(fence_flow.session, track, id) ==
         H2_PAL_ERR_BUSY);
  assert(h2_gizclaw_session_audio_start(fence_flow.session) == H2_PAL_ERR_BUSY);
  assert(h2_gizclaw_session_snapshot(fence_flow.session, &after) == H2_PAL_OK);
  assert(after.revision == before.revision &&
         after.generation == before.generation &&
         after.conversation == before.conversation &&
         after.conversation_input_open == before.conversation_input_open &&
         after.last_error == before.last_error);
  h2_gizclaw_pcm_capture_snapshot_t snapshot = capture_snapshot(track, id);
  assert(snapshot.state == H2_GIZCLAW_PCM_CAPTURE_FROZEN && !snapshot.adopted &&
         !snapshot.consumer_busy && snapshot.pending_bytes == sizeof(pcm));
  h2_gizclaw_audio_input_state_t input = {0};
  assert(h2_gizclaw_service_audio_input_snapshot(service, &input) == H2_PAL_OK);
  assert(!input.active && input.generation == 0u);
  assert(h2_gizclaw_req_cancel(speech) == H2_PAL_OK);
  assert(h2_gizclaw_req_wait(speech, 2000u) == H2_PAL_ERR_CLOSED);
  wait_for_count(&wire.destroys, 1u);
  h2_gizclaw_req_release(speech);
  assert(h2_atomic_load(&service->speech_request) == NULL);
  h2_gizclaw_async_rpc_test_set_ops(NULL);
  s_speech = NULL;
  /* The same local window remains available to its Session owner. */
  assert(h2_gizclaw_session_audio_adopt(fence_flow.session, track, id) ==
         H2_PAL_OK);
  assert(capture_snapshot(track, id).adopted);
  for (unsigned spins = 0u; spins < 2000u && !h2_atomic_load(&test.done);
       ++spins) {
    assert(h2_gizclaw_service_poll(service, 8u, NULL) == H2_PAL_OK);
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
  }
  assert(h2_atomic_load(&test.done) && test.result == H2_PAL_OK);
  assert(h2_atomic_load(&test.audio_eos) && h2_atomic_load(&test.eos) &&
         !h2_atomic_load(&test.canceled));
  conversation_wait_packets(&test, 3u);
  snapshot = capture_snapshot(track, id);
  assert(snapshot.state == H2_GIZCLAW_PCM_CAPTURE_DONE &&
         snapshot.captured_bytes == sizeof(pcm) &&
         snapshot.pending_bytes == 0u && !snapshot.consumer_busy);
  h2_gizclaw_session_conversation_release(fence_flow.session, conversation);
  assert(h2_gizclaw_session_destroy(&fence_flow.session) == H2_PAL_OK);
  assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
  h2_gizclaw_test_set_event_ops(NULL, NULL, NULL, NULL);
  h2_gizclaw_test_set_packet_read(NULL, NULL);
  h2_gizclaw_service_test_set_client_ops(NULL);
  s_conversation = NULL;
}

static void* capture_control_end_entry(void* user) {
  capture_control_fault_t* fault = user;
  capture_control_task = true;
  fault->control_result = h2_gizclaw_service_audio_end(fault->service);
  capture_control_task = false;
  return NULL;
}

static void capture_completion(void* user,
                               h2_gizclaw_conversation_t* conversation,
                               const h2_gizclaw_operation_result_t* result) {
  capture_control_fault_t* fault = s_capture_control_fault;
  assert(++fault->completions == 1u);
  conversation_test_complete(user, conversation, result);
}

static void test_conversation_completion_retries_owner_lock(void) {
  for (unsigned scenario = 0u; scenario < 4u; ++scenario) {
    const h2_pal_result_t retry_error =
        scenario < 2u ? H2_PAL_ERR_IO : H2_PAL_ERR_TIMEOUT;
    const bool stop_before_retry = (scenario & 1u) != 0u;
    test_env_t env;
    h2_gizclaw_service_t* service = create_service(&env, 4u);
    conversation_test_t test = {.service = service,
                                .env = &env,
                                .app_thread = pthread_self(),
                                .mode = 28u};
    conversation_test_atomics_init(&test);
    capture_conversation_transport(&test);
    capture_control_fault_t fault = {.service = service,
                                     .original = service->config.sync,
                                     .fail_mutex = service->audio_mutex,
                                     .lock_error = retry_error};
    assert(pthread_mutex_init(&fault.gate, NULL) == 0);
    assert(pthread_cond_init(&fault.progress, NULL) == 0);
    h2_pal_sync_vtable_t sync_vtable = *fault.original->vtable;
    sync_vtable.create_mutex = capture_control_create_mutex;
    sync_vtable.destroy_mutex = capture_control_destroy_mutex;
    sync_vtable.lock_mutex = capture_control_lock;
    const h2_pal_sync_api_t sync = {.user = fault.original->user,
                                    .vtable = &sync_vtable};
    s_capture_control_fault = &fault;
    service->config.sync = &sync;
    h2_gizclaw_track_t* track = NULL;
    const h2_gizclaw_pcm_track_config_t config = {
        .allocator = service->client_config.allocator, .sync = &sync};
    assert(h2_gizclaw_pcm_track_create(&config, &track) == H2_PAL_OK);
    assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
    h2_gizclaw_pcm_capture_id_t id = 0u;
    assert(h2_gizclaw_pcm_capture_begin(track, &id) == H2_PAL_OK);
    assert(h2_gizclaw_pcm_capture_end(track, id) == H2_PAL_OK);
    h2_gizclaw_conversation_t* conversation = NULL;
    assert(h2_gizclaw_conversation_create(
               service, (h2_gizclaw_str_t){"test", 4u}, NULL,
               capture_completion, &test, &conversation) == H2_PAL_OK);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_audio_adopt(service, track, id) == H2_PAL_OK);
    const void* owner = service->audio_input_owner;
    assert(owner != NULL && fault.input_mutex != NULL);
    pthread_t control;
    assert(pthread_create(&control, NULL, capture_control_end_entry, &fault) ==
           0);
    assert(pthread_mutex_lock(&fault.gate) == 0);
    while (!fault.control_entered)
      assert(pthread_cond_wait(&fault.progress, &fault.gate) == 0);
    assert(pthread_mutex_unlock(&fault.gate) == 0);
    /* END owns audio_mutex and has borrowed the published request, but has
     * not acquired its input mutex. The independent frozen input can finish. */
    h2_atomic_store(&test.connect_gate, true);
    size_t queued = 0u;
    for (unsigned spins = 0u; spins < 2000u && queued == 0u; ++spins) {
      assert(h2_pal_mutex_lock(&sync, service->mutex) == H2_PAL_OK);
      queued = service->dispatch_item_count;
      assert(h2_pal_mutex_unlock(&sync, service->mutex) == H2_PAL_OK);
      if (queued == 0u)
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
    }
    assert(queued == 1u && h2_atomic_load(&test.eos) &&
           !h2_atomic_load(&test.audio_bos));
    capture_control_fail_after = 1u;
    size_t dispatched = SIZE_MAX;
    assert(h2_gizclaw_service_poll(service, 8u, &dispatched) == retry_error);
    assert(dispatched == 0u && capture_control_fail_after == 0u &&
           fault.failures == 1u && fault.completions == 0u &&
           fault.input_destroys == 0u && !h2_atomic_load(&test.done));
    h2_gizclaw_operation_t* pending =
        h2_atomic_load(&service->pending_completion);
    assert(pending != NULL && pending->user == owner &&
           pending->caller_reference && pending->internal_reference);
    assert(service->audio_input_owner == owner && service->active_count == 1u &&
           service->caller_reference_count == 1u);
    assert(capture_snapshot(track, id).consumer_busy);
    assert(pthread_mutex_lock(&fault.gate) == 0);
    fault.resume_control = true;
    assert(pthread_cond_broadcast(&fault.progress) == 0);
    assert(pthread_mutex_unlock(&fault.gate) == 0);
    assert(pthread_join(control, NULL) == 0);
    /* Completion published terminal before its owner-lock failure. The late
     * END observes CLOSED, using the still-live request and input mutex. */
    assert(fault.control_result == H2_PAL_ERR_CLOSED &&
           fault.input_destroys == 0u);
    if (stop_before_retry) {
      assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
      assert(h2_atomic_load(&service->pending_completion) == pending &&
             service->active_count == 1u && fault.input_destroys == 0u);
    }
    /* A repeated pending retry must preserve even TIMEOUT, rather than
     * normalize it to the dispatch queue's empty result, including after stop.
     */
    capture_control_fail_after = 1u;
    dispatched = SIZE_MAX;
    assert(h2_gizclaw_service_poll(service, 8u, &dispatched) == retry_error);
    assert(dispatched == 0u && capture_control_fail_after == 0u &&
           fault.failures == 2u && fault.completions == 0u &&
           fault.input_destroys == 0u && !h2_atomic_load(&test.done));
    assert(h2_atomic_load(&service->pending_completion) == pending &&
           pending->user == owner && pending->caller_reference &&
           pending->internal_reference && service->active_count == 1u &&
           service->caller_reference_count == 1u);
    /* Recovery completes the retained operation exactly once. */
    assert(h2_gizclaw_service_poll(service, 8u, &dispatched) == H2_PAL_OK);
    assert(dispatched == 1u && fault.completions == 1u &&
           fault.input_destroys == 1u && h2_atomic_load(&test.done) &&
           test.result == H2_PAL_OK);
    assert(h2_atomic_load(&service->pending_completion) == NULL &&
           service->active_count == 0u &&
           service->caller_reference_count == 0u);
    assert(!capture_snapshot(track, id).consumer_busy);
    assert(h2_gizclaw_service_poll(service, 8u, &dispatched) == H2_PAL_OK);
    assert(dispatched == 0u && fault.completions == 1u &&
           fault.input_destroys == 1u);
    h2_gizclaw_conversation_release(conversation);
    assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_OK);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
    h2_gizclaw_test_set_event_ops(NULL, NULL, NULL, NULL);
    h2_gizclaw_test_set_packet_read(NULL, NULL);
    h2_gizclaw_service_test_set_client_ops(NULL);
    s_conversation = NULL;
    s_capture_control_fault = NULL;
    assert(pthread_cond_destroy(&fault.progress) == 0);
    assert(pthread_mutex_destroy(&fault.gate) == 0);
  }
}

static void test_conversation_adopts_local_capture(void) {
  for (unsigned pending_frame = 0u; pending_frame < 2u; ++pending_frame) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_service(&env, 8u);
    conversation_test_t test = {
        .service = service, .env = &env, .app_thread = pthread_self()};
    conversation_test_atomics_init(&test);
    s_conversation = &test;
    static const h2_gizclaw_service_client_ops_t ops = {
        .connect = conversation_test_connect, .poll = conversation_test_poll};
    h2_gizclaw_service_test_set_client_ops(&ops);
    h2_gizclaw_test_set_event_ops(conversation_test_send,
                                  conversation_test_read_event,
                                  conversation_test_close_event, &test);
    h2_gizclaw_test_set_packet_read(conversation_test_read_packet, &test);
    static const h2_pal_http_api_t http = {0};
    static const h2_pal_crypto_api_t crypto = {0};
    static const h2_pal_webrtc_api_t webrtc = {0};
    service->client_config.http = &http;
    service->client_config.crypto = &crypto;
    service->client_config.webrtc = &webrtc;
    service->client_config.time = h2_desktop_platform_time_api();
    service->client_config.connect_timeout_ms = 1000;
    service->client_config.server_endpoint =
        (h2_gizclaw_str_t){"127.0.0.1:1", 11};
    service->client_config.private_key = (h2_gizclaw_str_t){"test-key", 8};
    service->config.client_config = &service->client_config;
    service->config.on_event = NULL;
    service->config.prepare = NULL;
    service->config.cleanup = NULL;
    service->config.terminal = NULL;
    h2_gizclaw_track_t* track = NULL;
    const h2_gizclaw_pcm_track_config_t config = {
        .allocator = service->client_config.allocator,
        .sync = service->config.sync,
        .uplink_capacity = 8192u,
        .downlink_capacity = 16384u};
    assert(h2_gizclaw_pcm_track_create(&config, &track) == H2_PAL_OK);
    assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
    const uint8_t ambient[2] = {0xff, 0xee};
    assert(h2_gizclaw_pcm_track_write(track, ambient, sizeof(ambient)) ==
           H2_PAL_OK);
    uint8_t pcm[12u * 640u + 100u];
    for (size_t i = 0u; i < sizeof(pcm); ++i) pcm[i] = (uint8_t)(i % 127u);
    h2_gizclaw_pcm_capture_id_t id = 0u;
    assert(h2_gizclaw_pcm_capture_begin(track, &id) == H2_PAL_OK);
    const size_t prefix = pending_frame ? sizeof(pcm) - 100u : sizeof(pcm);
    capture_pcm(track, id, pcm, prefix);
    if (pending_frame)
      assert(h2_gizclaw_pcm_capture_frame_acquire(track, id) == H2_PAL_OK);
    else
      assert(h2_gizclaw_pcm_capture_end(track, id) == H2_PAL_OK);
    /* All local samples predate both the logical route and Peer readiness. */
    assert(capture_snapshot(track, id).pending_bytes == prefix);
    assert(!capture_snapshot(track, id).adopted);
    assert(h2_gizclaw_service_audio_adopt(service, track, id) ==
           H2_PAL_ERR_INVALID_STATE);
    assert(!capture_snapshot(track, id).adopted);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    h2_gizclaw_conversation_t* conversation = NULL;
    assert(h2_gizclaw_conversation_create(
               service, (h2_gizclaw_str_t){"test", 4u}, NULL,
               conversation_test_complete, &test, &conversation) == H2_PAL_OK);
    assert(h2_gizclaw_service_audio_adopt(service, track, id) == H2_PAL_OK);
    assert(capture_snapshot(track, id).adopted);
    assert(capture_snapshot(track, id).consumer_busy);
    assert(!h2_atomic_load(&test.connected) && !h2_atomic_load(&test.bos));
    h2_atomic_store(&test.connect_gate, true);
    if (pending_frame) {
      for (unsigned spins = 0u;
           spins < 2000u && capture_snapshot(track, id).pending_bytes != 0u;
           ++spins)
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
      assert(capture_snapshot(track, id).pending_bytes == 0u);
      assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
      h2_gizclaw_pcm_capture_snapshot_t stopping = capture_snapshot(track, id);
      assert(stopping.state == H2_GIZCLAW_PCM_CAPTURE_STOPPING &&
             stopping.producer_busy);
      /* The network advances while the mic owns the last frame. END has not
       * committed input and must not put either EOS on the wire yet. */
      conversation_test_probe(&test);
      bool ended = true, empty = true;
      size_t end_downlink_write_index = 0u;
      assert(h2_gizclaw_conversation_audio_end_snapshot_internal(
                 conversation, &ended, &empty, &end_downlink_write_index) ==
             H2_PAL_OK);
      assert(!ended && !h2_atomic_load(&test.audio_eos) &&
             !h2_atomic_load(&test.eos) && !h2_atomic_load(&test.done));
      assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_ERR_BUSY);
      assert(h2_gizclaw_pcm_capture_frame_submit(track, id, pcm + prefix,
                                                 sizeof(pcm) - prefix,
                                                 H2_PAL_OK) == H2_PAL_OK);
    }
    /* Neither END path requires a caller drain loop or a second end call. */
    for (unsigned spins = 0u; spins < 4000u && !h2_atomic_load(&test.done);
         ++spins) {
      assert(h2_gizclaw_service_poll(service, 32u, NULL) == H2_PAL_OK);
      h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
    }
    assert(h2_atomic_load(&test.done) && test.result == H2_PAL_OK);
    bool ended_after_dispatch = false, empty_after_dispatch = true;
    size_t end_downlink_write_index = 0u;
    assert(h2_gizclaw_conversation_audio_end_snapshot_internal(
               conversation, &ended_after_dispatch, &empty_after_dispatch,
               &end_downlink_write_index) == H2_PAL_OK);
    assert(ended_after_dispatch && !empty_after_dispatch);
    assert(h2_atomic_load(&test.audio_eos) && h2_atomic_load(&test.eos));
    assert(!h2_atomic_load(&test.canceled));
    conversation_read_owned(track, test.output, 13u * 640u);
    conversation_wait_packets(&test, 13u);
    h2_gizclaw_pcm_capture_snapshot_t finished = capture_snapshot(track, id);
    assert(finished.state == H2_GIZCLAW_PCM_CAPTURE_DONE &&
           !finished.producer_busy && !finished.consumer_busy &&
           finished.pending_bytes == 0u &&
           finished.captured_bytes == sizeof(pcm));
    /* Compare with the same public Opus codec contract, including zero padding
     * of the 100-byte tail. Losing the early prefix changes every reply frame.
     */
    int error = OPUS_OK;
    OpusEncoder* encoder =
        opus_encoder_create(16000, 1, OPUS_APPLICATION_VOIP, &error);
    assert(encoder != NULL && error == OPUS_OK);
    assert(opus_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(0)) == OPUS_OK);
    OpusDecoder* decoder = opus_decoder_create(16000, 1, &error);
    assert(decoder != NULL && error == OPUS_OK);
    for (size_t frame = 0u; frame < 13u; ++frame) {
      int16_t samples[320] = {0}, decoded[320];
      uint8_t encoded[H2_GIZCLAW_CONVERSATION_OPUS_MAX_BYTES];
      for (size_t i = 0u; i < 320u && frame * 640u + i * 2u < sizeof(pcm);
           ++i) {
        const size_t offset = frame * 640u + i * 2u;
        samples[i] =
            (int16_t)((uint16_t)pcm[offset] | (uint16_t)pcm[offset + 1u] << 8);
      }
      const int len =
          opus_encode(encoder, samples, 320, encoded, sizeof(encoded));
      assert(len > 0 &&
             opus_decode(decoder, encoded, len, decoded, 320, 0) == 320);
      for (size_t i = 0u; i < 320u; ++i) {
        const size_t offset = frame * 640u + i * 2u;
        assert(test.output[offset] == (uint8_t)(uint16_t)decoded[i]);
        assert(test.output[offset + 1u] ==
               (uint8_t)((uint16_t)decoded[i] >> 8));
      }
    }
    opus_decoder_destroy(decoder);
    opus_encoder_destroy(encoder);
    h2_gizclaw_conversation_release(conversation);
    assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_OK);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
    h2_gizclaw_test_set_event_ops(NULL, NULL, NULL, NULL);
    h2_gizclaw_test_set_packet_read(NULL, NULL);
    h2_gizclaw_service_test_set_client_ops(NULL);
  }
}

/* A fake Peer verifies the wire events and answers a text input with audio. */
typedef struct conversation_text_test {
  conversation_test_t base;
  char expected[H2_GIZCLAW_CONVERSATION_TEXT_MAX_BYTES + 1u];
  unsigned attempts, completions;
} conversation_text_test_t;

static int conversation_text_read(void* user, gzc_event_stream_t* stream,
                                  int timeout, gzc_peer_event_t* event) {
  (void)user;
  (void)stream;
  (void)timeout;
  (void)event;
  return GZC_ERR_WOULD_BLOCK;
}

static int conversation_text_send(void* user, gzc_event_stream_t* stream,
                                  const gzc_peer_event_t* event) {
  conversation_text_test_t* test = user;
  assert(!pthread_equal(pthread_self(), test->base.app_thread));
  assert(event->version == GZC_PEER_EVENT_VERSION);
  if (event->type == gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_BOS) {
    assert(event->which_payload == gizclaw_events_v1_PeerEvent_bos_tag);
    assert(strcmp(event->payload.bos.label, "demo-home") == 0);
    assert(event->payload.bos.timestamp_unix_ms == 0);
  }
  if (event->type != gizclaw_events_v1_PeerEventType_PEER_EVENT_TYPE_TEXT_DONE)
    return conversation_test_send(&test->base, stream, event);
  assert(event->which_payload == gizclaw_events_v1_PeerEvent_text_done_tag);
  assert(h2_atomic_load(&test->base.bos));
  assert(!h2_atomic_load(&test->base.eos));
  assert(event->payload.text_done.sequence == 1u);
  assert(event->payload.text_done.timestamp_unix_ms == 0);
  assert(test->base.stream[0] != '\0');
  assert(strcmp(event->payload.text_done.stream_id, test->base.stream) == 0);
  assert(strcmp(event->payload.text_done.label, "demo-home") == 0);
  assert(strcmp(event->payload.text_done.text, test->expected) == 0);
  size_t encoded_size = 0u;
  assert(pb_get_encoded_size(&encoded_size, gizclaw_events_v1_PeerEvent_fields,
                             event));
  uint8_t* encoded = malloc(encoded_size);
  gzc_peer_event_t* decoded = calloc(1u, sizeof(*decoded));
  assert(encoded != NULL && decoded != NULL);
  pb_ostream_t output = pb_ostream_from_buffer(encoded, encoded_size);
  assert(pb_encode(&output, gizclaw_events_v1_PeerEvent_fields, event));
  pb_istream_t input = pb_istream_from_buffer(encoded, output.bytes_written);
  assert(pb_decode(&input, gizclaw_events_v1_PeerEvent_fields, decoded));
  assert(decoded->type == event->type);
  assert(strcmp(decoded->payload.text_done.text, test->expected) == 0);
  assert(strcmp(decoded->payload.text_done.stream_id, test->base.stream) == 0);
  assert(strcmp(decoded->payload.text_done.label, "demo-home") == 0);
  assert(decoded->payload.text_done.sequence == 1u);
  free(decoded);
  free(encoded);
  ++test->attempts;
  if (test->base.mode == 2 && test->attempts <= 3u)
    return test->attempts % 2u ? GZC_ERR_WOULD_BLOCK : GZC_ERR_TIMEOUT;
  if (test->base.mode == 3) return GZC_ERR_INVALID_ARGUMENT;
  if (test->base.mode == 4) return GZC_ERR_WOULD_BLOCK;
  h2_atomic_store(&test->base.eos, true);
  return GZC_OK;
}

static h2_pal_result_t conversation_text_poll(h2_gizclaw_client_t* client,
                                              int timeout_ms) {
  (void)client;
  (void)timeout_ms;
  conversation_test_t* test = s_conversation;
  /* Only reply after completion has been dispatched, proving the downlink
   * outlives the text operation. */
  if (h2_atomic_load(&test->done) && test->result == H2_PAL_OK &&
      !h2_atomic_load(&test->reply_sent) && test->mode != 6) {
    const h2_pal_result_t rc = h2_gizclaw_service_media_write_opus(
        test->service, test->server_packet, test->server_packet_len);
    if (rc == H2_PAL_OK)
      h2_atomic_store(&test->reply_sent, true);
    else
      assert(rc == H2_PAL_ERR_WOULD_BLOCK);
  }
  return H2_PAL_ERR_WOULD_BLOCK;
}

static void conversation_text_complete(
    void* user, h2_gizclaw_conversation_t* conversation,
    const h2_gizclaw_operation_result_t* result) {
  conversation_text_test_t* test = user;
  ++test->completions;
  assert(test->completions == 1u);
  conversation_test_complete(&test->base, conversation, result);
}

static void test_conversation_send_text(void) {
  for (unsigned mode = 0; mode < 7u; ++mode) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_service(&env, 8);
    conversation_text_test_t text_test = {.base = {.service = service,
                                                   .env = &env,
                                                   .app_thread = pthread_self(),
                                                   .mode = mode}};
    conversation_test_atomics_init(&text_test.base);
    conversation_test_t* base = &text_test.base;
    s_conversation = base;
    static const h2_gizclaw_service_client_ops_t ops = {
        .connect = conversation_test_connect, .poll = conversation_text_poll};
    h2_gizclaw_service_test_set_client_ops(&ops);
    h2_gizclaw_test_set_event_ops(conversation_text_send,
                                  conversation_text_read,
                                  conversation_test_close_event, &text_test);
    static const h2_pal_http_api_t http = {0};
    static const h2_pal_crypto_api_t crypto = {0};
    static const h2_pal_webrtc_api_t webrtc = {0};
    service->client_config.http = &http;
    service->client_config.crypto = &crypto;
    service->client_config.webrtc = &webrtc;
    service->client_config.time = h2_desktop_platform_time_api();
    service->client_config.connect_timeout_ms = mode == 5 ? 20 : 1000;
    service->client_config.server_endpoint =
        (h2_gizclaw_str_t){"127.0.0.1:1", 11};
    service->client_config.private_key = (h2_gizclaw_str_t){"test-key", 8};
    service->config.client_config = &service->client_config;
    service->config.on_event = NULL;
    service->config.prepare = NULL;
    service->config.cleanup = NULL;
    service->config.terminal = NULL;
    const h2_pal_task_vtable_t task_vt = {.start = conversation_test_start_task,
                                          .join = conversation_test_join_task};
    const h2_pal_task_api_t task_api = {.user = base, .vtable = &task_vt};
    service->config.task = &task_api;
    service->client_config.connect_timeout_ms = mode == 4 ? 20 : 1000;
    const h2_gizclaw_track_vtable_t track_vt = {
        .write = conversation_test_track_write};
    h2_gizclaw_track_t track = {.user = base, .vtable = &track_vt};
    if (mode != 6)
      assert(h2_gizclaw_service_set_track(service, &track) == H2_PAL_OK);
    fixture_t fixture = {0};
    make_packet(&fixture, 1u);
    memcpy(base->server_packet, fixture.packet, fixture.packet_len);
    base->server_packet_len = fixture.packet_len;
    h2_gizclaw_conversation_t* conversation = NULL;
    assert(
        h2_gizclaw_conversation_create(service, (h2_gizclaw_str_t){"test", 4u},
                                       NULL, conversation_text_complete,
                                       &text_test, &conversation) == H2_PAL_OK);
    const h2_gizclaw_str_t hello = {"开始", 6u};
    assert(conversation_send_text(NULL, hello) == H2_PAL_ERR_INVALID_ARG);
    assert(conversation_send_text(conversation, hello) ==
           H2_PAL_ERR_INVALID_STATE);
    const h2_gizclaw_str_t invalid[] = {
        {NULL, 1u},
        {"", 0u},
        {"x", H2_GIZCLAW_CONVERSATION_TEXT_MAX_BYTES + 1u},
        {"a\0b", 3u},
        {"\xc0\xaf", 2u},
        {"\xed\xa0\x80", 3u},
        {"\xf0\x9f", 2u}};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
      assert(conversation_send_text(conversation, invalid[i]) ==
             H2_PAL_ERR_INVALID_ARG);
    assert(text_test.completions == 0u);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    char input[H2_GIZCLAW_CONVERSATION_TEXT_MAX_BYTES];
    size_t len = mode == 1 ? sizeof(input) : hello.len;
    memset(input, 'x', sizeof(input));
    if (mode != 1) memcpy(input, hello.data, len);
    memcpy(text_test.expected, input, len);
    assert(conversation_send_text(conversation,
                                  (h2_gizclaw_str_t){input, len}) == H2_PAL_OK);
    memset(input, 'z', sizeof(input)); /* Admission owns a copy. */
    assert(conversation_send_text(conversation, hello) == H2_PAL_ERR_BUSY);
    assert(h2_gizclaw_service_audio_start(service) == H2_PAL_ERR_INVALID_STATE);
    assert(h2_atomic_load(&service->media_request) == NULL);
    assert(!h2_atomic_load(&base->bos) && text_test.completions == 0u);
    if (mode == 5)
      assert(h2_gizclaw_conversation_cancel(conversation) == H2_PAL_OK);
    h2_atomic_store(&base->connect_gate, true);
    for (unsigned i = 0; i < 2000 && !h2_atomic_load(&base->done); ++i) {
      assert(h2_gizclaw_service_poll(service, 8u, NULL) == H2_PAL_OK);
      h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
    }
    assert(h2_atomic_load(&base->done));
    const h2_pal_result_t expected = mode == 3   ? H2_PAL_ERR_INVALID_ARG
                                     : mode == 4 ? H2_PAL_ERR_TIMEOUT
                                     : mode == 5 ? H2_PAL_ERR_CLOSED
                                                 : H2_PAL_OK;
    assert(base->result == expected && text_test.completions == 1u);
    if (expected == H2_PAL_OK) {
      assert(base->bos_attempts == 1u && h2_atomic_load(&base->eos));
      assert(text_test.attempts == (mode == 2 ? 4u : 1u));
      assert(base->sent_sequence == 1u); /* No extra EOS or audio BOS. */
      if (mode != 6) {
        conversation_wait_written(base, 640u);
        bool nonzero = false;
        for (size_t i = 0; i < 640u; ++i) nonzero |= base->output[i] != 0u;
        assert(nonzero);
      }
    }
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(conversation_send_text(conversation, hello) == H2_PAL_ERR_CLOSED);
    h2_gizclaw_conversation_release(conversation);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    h2_gizclaw_test_set_event_ops(NULL, NULL, NULL, NULL);
  }
}

typedef struct speed_wire_test {
  unsigned mode, starts, writes, finishes, next, destroys, cancels;
  size_t upload, download, accepted, input_produced, delivered;
  /* Written by the App dispatch, awaited by the fake RPC on the net owner. */
  h2_atomic_size_t output_consumed;
  bool await_output;
  uint64_t upload_started, download_started;
  uint32_t previous_timeout;
  h2_gizclaw_rpc_stream_fn receive;
  void* receive_user;
  uint8_t metadata[gizclaw_rpc_v1_SpeedTestResponse_size];
  size_t metadata_len;
  bool activity_clock_failed;
} speed_wire_test_t;

static void speed_wire_test_atomics_init(speed_wire_test_t* value) {
  assert(h2_atomic_size_init(&value->output_consumed, 0) == H2_ATOMIC_OK);
}

static speed_wire_test_t* s_speed_wire;

static h2_pal_result_t speed_test_clock(void* user, uint64_t* out_ms) {
  if (s_speed_wire != NULL && s_speed_wire->mode == 27u &&
      s_speed_wire->next == 2u && !s_speed_wire->activity_clock_failed) {
    s_speed_wire->activity_clock_failed = true;
    return H2_PAL_ERR_IO; /* Only the DATA activity timestamp is unavailable. */
  }
  return fake_req_clock(user, out_ms);
}

static h2_pal_result_t speed_test_input(void* user, uint8_t* buffer,
                                        size_t capacity, size_t* out_read) {
  speed_wire_test_t* wire = user;
  (void)buffer;
  assert(wire != NULL && out_read != NULL);
  const size_t remaining = wire->upload - wire->input_produced;
  *out_read = remaining < capacity ? remaining : capacity;
  wire->input_produced += *out_read;
  return H2_PAL_OK;
}

static h2_pal_result_t speed_test_output(void* user, const uint8_t* data,
                                         size_t length, size_t* out_written) {
  speed_wire_test_t* wire = user;
  assert(wire != NULL && out_written != NULL);
  if (length != 0u) assert(data != NULL);
  h2_atomic_fetch_add(&wire->output_consumed, length);
  *out_written = length;
  return H2_PAL_OK;
}

static int speed_wire_start(h2_gizclaw_client_t* client,
                            h2_gizclaw_rpc_method_t method,
                            h2_gizclaw_rpc_bytes_t payload, uint32_t timeout,
                            h2_gizclaw_rpc_stream_fn receive, void* user,
                            h2_gizclaw_rpc_request_t** out) {
  (void)client;
  speed_wire_test_t* wire = s_speed_wire;
  assert(method == H2_GIZCLAW_RPC_ALL_SPEED_TEST_RUN);
  assert(timeout > 0u && timeout <= wire->previous_timeout);
  wire->previous_timeout = timeout;
  gizclaw_rpc_v1_SpeedTestRequest params =
      gizclaw_rpc_v1_SpeedTestRequest_init_zero;
  pb_istream_t input = pb_istream_from_buffer(payload.data, payload.len);
  assert(pb_decode(&input, gizclaw_rpc_v1_SpeedTestRequest_fields, &params));
  assert(params.up_content_length == (int64_t)wire->upload &&
         params.down_content_length == (int64_t)wire->download);
  *out = NULL;
  ++wire->starts;
  if (wire->mode != 10u) h2_atomic_fetch_add(&s_env->clock_ms, 10u);
  if (wire->mode == 8u || (wire->mode == 3u && wire->starts < 4u))
    return H2_PAL_ERR_WOULD_BLOCK;
  if (wire->mode == 13u) return H2_PAL_ERR_IO;
  wire->upload_started = h2_atomic_load(&s_env->clock_ms);
  wire->receive = receive;
  wire->receive_user = user;
  *out = (h2_gizclaw_rpc_request_t*)wire;
  return H2_PAL_OK;
}

static int speed_wire_write(h2_gizclaw_rpc_request_t* request,
                            const uint8_t* data, size_t len) {
  speed_wire_test_t* wire = (speed_wire_test_t*)request;
  assert(wire == s_speed_wire && len > 0u &&
         len <= H2_GIZCLAW_STREAM_INPUT_BYTES);
  ++wire->writes;
  if (wire->mode != 10u) h2_atomic_fetch_add(&s_env->clock_ms, 10u);
  for (size_t i = 0u; i < len; ++i) assert(data[i] == 0u);
  if (wire->mode == 4u && wire->writes < 4u) return H2_PAL_ERR_WOULD_BLOCK;
  assert(len <= wire->upload - wire->accepted);
  wire->accepted += len;
  return H2_PAL_OK;
}

static int speed_wire_finish(h2_gizclaw_rpc_request_t* request) {
  speed_wire_test_t* wire = (speed_wire_test_t*)request;
  assert(wire == s_speed_wire && wire->accepted == wire->upload);
  if (wire->mode != 10u) h2_atomic_fetch_add(&s_env->clock_ms, 10u);
  return wire->mode == 4u && ++wire->finishes < 4u ? H2_PAL_ERR_WOULD_BLOCK
                                                   : H2_PAL_OK;
}

static int speed_wire_result(h2_gizclaw_rpc_request_t* request,
                             h2_gizclaw_rpc_response_t* out) {
  speed_wire_test_t* wire = (speed_wire_test_t*)request;
  assert(wire == s_speed_wire);
  memset(out, 0, sizeof(*out));
  /* Stall at a real RPC boundary: response only, partial DATA, complete DATA,
   * or accepted EOS while the SDK request remains pending. */
  if (wire->mode >= 22u && wire->next >= (wire->mode == 22u   ? 1u
                                          : wire->mode == 25u ? 3u
                                                              : 2u)) {
    /* Let the real direction worker and App dispatch hand every delivered
     * byte to output_write before advancing this fake deadline / delivering
     * the terminal error: teardown drops frames still queued. Without an
     * output sink (sync helper) nothing below asserts consumption. */
    if (wire->await_output) {
      for (unsigned i = 0u;
           h2_atomic_load(&wire->output_consumed) < wire->delivered; ++i) {
        assert(i < 5000u && "delivered DATA never reached output_write");
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
      }
    } else {
      h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 5u);
    }
    h2_atomic_fetch_add(&s_env->clock_ms, 100u);
    return wire->mode == 26u ? H2_PAL_ERR_CLOSED : H2_PAL_ERR_WOULD_BLOCK;
  }
  h2_gizclaw_rpc_stream_event_t event = {0};
  uint8_t bytes[258];
  for (size_t i = 0u; i < sizeof(bytes); ++i) bytes[i] = (uint8_t)i;
  if (wire->next == 0u) {
    event.kind = H2_GIZCLAW_RPC_STREAM_RESPONSE;
    event.result_payload =
        (h2_gizclaw_rpc_bytes_t){wire->metadata, wire->metadata_len};
    event.has_error = wire->mode == 7u;
    wire->download_started = h2_atomic_load(&s_env->clock_ms);
  } else if (wire->next == 1u && wire->download > 0u) {
    event.kind = H2_GIZCLAW_RPC_STREAM_DATA;
    event.data = (h2_gizclaw_rpc_bytes_t){
        bytes, wire->download + (wire->mode == 6u ? 1u : 0u) -
                   (wire->mode == 12u ? 1u : 0u)};
    if (wire->mode == 23u || wire->mode == 26u || wire->mode == 27u)
      event.data.len = 128u;
    if (wire->mode == 15u) bytes[0] ^= 1u;
    if (wire->mode == 16u) bytes[128] ^= 1u;
    if (wire->mode == 17u) bytes[256] ^= 1u;
    if (wire->mode == 18u) event.data.data = NULL;
    if (wire->mode == 21u) {
      const h2_gizclaw_rpc_stream_event_t empty = {
          .kind = H2_GIZCLAW_RPC_STREAM_DATA, .data = {NULL, 0u}};
      const int empty_rc = wire->receive(wire->receive_user, &empty);
      if (empty_rc != H2_PAL_OK) return empty_rc;
    }
    if (wire->mode == 19u || wire->mode == 20u) {
      // A split at a non-period boundary must retain the stream offset.
      event.data.len = 7u;
      const int prefix_rc = wire->receive(wire->receive_user, &event);
      if (prefix_rc != H2_PAL_OK) return prefix_rc;
      wire->delivered += event.data.len;
      if (wire->mode == 20u) bytes[7] ^= 1u;
      event.data = (h2_gizclaw_rpc_bytes_t){bytes + 7u, wire->download - 7u};
    }
  } else if (wire->next <= 2u) {
    if (wire->mode == 5u)
      return H2_PAL_OK; /* Successful handle but no EOS is not success. */
    event.kind = H2_GIZCLAW_RPC_STREAM_EOS;
    if (wire->mode != 10u)
      h2_atomic_store(&s_env->clock_ms, wire->mode == 11u ? 99u : 1000u);
    wire->next = 2u;
  } else {
    return H2_PAL_OK;
  }
  ++wire->next;
  const int rc = wire->receive(wire->receive_user, &event);
  if (rc == H2_PAL_OK && event.kind == H2_GIZCLAW_RPC_STREAM_DATA &&
      event.data.data != NULL)
    wire->delivered += event.data.len;
  return rc == H2_PAL_OK ? H2_PAL_ERR_WOULD_BLOCK : rc;
}

static void speed_wire_cancel(h2_gizclaw_rpc_request_t* request) {
  assert(request == (h2_gizclaw_rpc_request_t*)s_speed_wire);
  ++s_speed_wire->cancels;
}

static void speed_wire_destroy(h2_gizclaw_rpc_request_t* request) {
  assert(request == (h2_gizclaw_rpc_request_t*)s_speed_wire);
  ++s_speed_wire->destroys;
}

static void speed_wire_diagnostic(h2_gizclaw_rpc_request_t* request,
                                  h2_gizclaw_rpc_diagnostic_t* out) {
  speed_wire_test_t* wire = (speed_wire_test_t*)request;
  /* Capture must precede our own cleanup cancellation. */
  assert(wire->cancels == 0u);
  *out = (h2_gizclaw_rpc_diagnostic_t){
      .available = true,
      .completion_seen = wire->mode == 26u,
      .completion_gzc_rc = wire->mode == 26u ? -4321 : 0,
  };
}

typedef struct speed_log_capture {
  unsigned calls;
  char message[1024];
} speed_log_capture_t;

static int capture_speed_log(void* user, h2_pal_log_level_t level,
                             const char* scope, const char* message) {
  speed_log_capture_t* capture = user;
  if (strcmp(scope, "gizclaw") == 0 &&
      strstr(message, "request=speedtest stage=failed ") != NULL) {
    assert(level == H2_PAL_LOG_ERROR);
    ++capture->calls;
    (void)snprintf(capture->message, sizeof(capture->message), "%s", message);
  }
  return H2_PAL_OK;
}

static const h2_gizclaw_async_rpc_ops_t speed_wire_ops = {
    .diagnostic = speed_wire_diagnostic,
    .start_stream = speed_wire_start,
    .write = speed_wire_write,
    .finish_write = speed_wire_finish,
    .result = speed_wire_result,
    .cancel = speed_wire_cancel,
    .destroy = speed_wire_destroy,
};

typedef struct sync_speedtest_job {
  h2_gizclaw_service_t* service;
  size_t upload, download;
  h2_gizclaw_speedtest_result_t* result;
} sync_speedtest_job_t;

static h2_pal_result_t sync_speedtest_call(void* ctx) {
  sync_speedtest_job_t* job = ctx;
  return h2_gizclaw_rpc_speedtest(job->service, job->upload, job->download,
                                  1234u, job->result);
}

static void test_speedtest_managed_requests(void) {
  static const h2_pal_time_vtable_t clock_vtable = {
      .get_monotonic_ms = speed_test_clock,
      .get_wall_ms = fake_valid_wall,
      .get_wall_status = fake_valid_wall_status};
  for (unsigned mode = 0u; mode < 28u; ++mode) {
    if (mode == 8u)
      continue; /* Request wait timeout is covered by lifecycle tests. */
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    h2_pal_time_api_t time = {.user = &env, .vtable = &clock_vtable};
    service->client_config.time = &time;
    h2_atomic_store(&env.clock_ms, 100u);
    speed_log_capture_t capture = {0};
    const h2_pal_log_vtable_t log_vtable = {.write = capture_speed_log};
    const h2_pal_log_api_t log = {.user = &capture, .vtable = &log_vtable};
    service->client_config.log = &log;
    const bool upload_only =
        mode == 0u || mode == 3u || mode == 4u || mode == 8u || mode == 10u;
    speed_wire_test_t wire = {
        .mode = mode,
        .upload = upload_only ? 4099u : 0u,
        .download = upload_only ? 0u : 257u,
        .previous_timeout = 1234u,
    };
    speed_wire_test_atomics_init(&wire);
    wire.await_output = wire.download != 0u && mode != 1u;
    gizclaw_rpc_v1_SpeedTestResponse metadata =
        gizclaw_rpc_v1_SpeedTestResponse_init_zero;
    metadata.up_content_length = mode == 14u ? -1 : (int64_t)wire.upload;
    metadata.down_content_length =
        (int64_t)wire.download + (mode == 9u ? 1 : 0);
    pb_ostream_t output =
        pb_ostream_from_buffer(wire.metadata, sizeof(wire.metadata));
    assert(
        pb_encode(&output, gizclaw_rpc_v1_SpeedTestResponse_fields, &metadata));
    wire.metadata_len = output.bytes_written;
    s_speed_wire = &wire;
    h2_gizclaw_async_rpc_test_set_ops(&speed_wire_ops);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_speedtest(service, 1u, wire.upload,
                                           wire.download, 1234u,
                                           &request) == H2_PAL_OK);
    assert(wire.starts == 0u);
    h2_gizclaw_speedtest_result_t result;
    assert(h2_gizclaw_resp_parse_speedtest(request, &result) ==
           H2_PAL_ERR_INVALID_STATE);
    assert(h2_gizclaw_req_do(
               request, &wire,
               wire.upload != 0u && mode != 0u ? speed_test_input : NULL,
               wire.await_output ? speed_test_output : NULL,
               NULL) == H2_PAL_OK);
    const int expected =
        mode >= 22u ? (mode == 26u ? H2_PAL_ERR_CLOSED : H2_PAL_ERR_TIMEOUT)
        : (mode == 5u || mode == 13u) ? H2_PAL_ERR_IO
        : (mode == 6u || mode == 9u || mode == 12u || mode == 14u ||
           (mode >= 15u && mode <= 18u) || mode == 20u)
            ? H2_PAL_ERR_FORMAT
        : mode == 7u  ? H2_GIZCLAW_ERR_REMOTE
        : mode == 11u ? H2_PAL_ERR_INVALID_STATE
        : mode == 8u  ? H2_PAL_ERR_TIMEOUT
                      : H2_PAL_OK;
    const int wait_rc = app_wait_request(service, request);
    if (wait_rc != expected)
      fprintf(stderr, "speedtest mode=%u expected=%d actual=%d\n", mode,
              expected, wait_rc);
    assert(wait_rc == expected);
    assert(h2_gizclaw_resp_parse_speedtest(request, &result) == expected);
    assert(capture.calls == (expected == H2_PAL_OK ? 0u : 1u));
    if (mode >= 22u) {
      const size_t received =
          mode == 22u
              ? 0u
              : (mode == 23u || mode == 26u || mode == 27u ? 128u
                                                           : wire.download);
      /* These assertions couple failure diagnostics to actual ingress and
       * parser state, not merely to the existence of a log format string. */
      const size_t consumed = h2_atomic_load(&wire.output_consumed);
      if (consumed != received)
        fprintf(stderr, "mode=%u consumed=%zu expected=%zu %s\n", mode,
                consumed, received, capture.message);
      assert(consumed == received);
      char field[64];
      (void)snprintf(field, sizeof(field), "rx_data=%zu ", received);
      assert(strstr(capture.message, field) != NULL);
      assert(strstr(capture.message, "seq=0 ") == NULL);
      assert(strstr(capture.message, "identity=1 direction=download") != NULL);
      assert(strstr(capture.message, "tx_target=0 rx_target=257") != NULL);
      assert(strstr(capture.message,
                    mode == 22u   ? "activity_seen=0 idle_valid=0"
                    : mode == 27u ? "activity_seen=1 idle_valid=0"
                                  : "activity_seen=1 idle_valid=1") != NULL);
      assert(strstr(capture.message,
                    mode == 25u ? "eos_seen=1 " : "eos_seen=0 ") != NULL);
      assert(strstr(capture.message, "rpc_result_ok=0") != NULL);
      if (mode == 26u)
        assert(strstr(capture.message,
                      "sdk_completion_seen=1 sdk_completion_gzc_rc=-4321") !=
               NULL);
    }

    if (expected == H2_PAL_OK) {
      assert(result.upload_bytes == wire.upload &&
             result.download_bytes == wire.download);
      if (wire.upload > 0u) {
        assert(result.upload_elapsed_ms == (mode == 10u ? 1u : 900u));
        assert(result.upload_bits_per_second ==
               wire.upload * 8000u / result.upload_elapsed_ms);
        assert(mode == 10u || result.upload_elapsed_ms > 500u);
      } else {
        assert(result.upload_elapsed_ms == 0u &&
               result.upload_bits_per_second == 0u);
      }
      if (wire.download > 0u) {
        assert(result.elapsed_ms == (mode == 10u ? 1u : 900u));
        assert(result.download_bits_per_second ==
               wire.download * 8000u / result.elapsed_ms);
      } else {
        assert(result.elapsed_ms == 0u &&
               result.download_bits_per_second == 0u);
      }
    } else {
      assert(result.upload_bytes == 0u && result.download_bytes == 0u &&
             result.upload_elapsed_ms == 0u && result.elapsed_ms == 0u &&
             result.upload_bits_per_second == 0u &&
             result.download_bits_per_second == 0u);
    }
    h2_gizclaw_req_release(request);
    assert(wire.destroys == (mode == 8u || mode == 13u ? 0u : 1u));
    if (mode == 3u) assert(wire.starts == 4u && wire.accepted == wire.upload);
    if (mode == 4u)
      assert(wire.writes ==
                 3u + (wire.upload + H2_GIZCLAW_STREAM_INPUT_BYTES - 1u) /
                          H2_GIZCLAW_STREAM_INPUT_BYTES &&
             wire.finishes == 4u && wire.accepted == wire.upload);
    {
      wire.starts = wire.writes = wire.finishes = wire.next = wire.accepted =
          0u;
      wire.input_produced = wire.delivered = 0u;
      h2_atomic_store(&wire.output_consumed, 0u);
      wire.await_output = false; /* The sync helper has no output sink. */
      wire.destroys = wire.cancels = 0u;
      wire.previous_timeout = 1234u;
      capture.calls = 0u;
      wire.activity_clock_failed = false;
      h2_atomic_store(&env.clock_ms, 100u);
      const h2_gizclaw_speedtest_result_t request_result = result;
      memset(&result, 0xa5, sizeof(result));
      sync_speedtest_job_t job = {.service = service,
                                  .upload = wire.upload,
                                  .download = wire.download,
                                  .result = &result};
      assert(app_call_sync(service, sync_speedtest_call, &job) == expected);
      assert(capture.calls == (expected == H2_PAL_OK ? 0u : 1u));
      assert(memcmp(&result, &request_result, sizeof(result)) == 0);
      assert(wire.destroys == (mode == 8u || mode == 13u ? 0u : 1u));
    }
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

typedef struct stream_handoff_test {
  h2_gizclaw_rpc_stream_fn ingress;
  void* ingress_user;
  pthread_t app, owner, consumer;
  unsigned mode, next, frames;
  size_t upload, accepted, input_produced, output_consumed;
  const h2_pal_mem_api_t* base_allocator;
  h2_gizclaw_service_t* service;
  int stop_result;
  h2_pal_task_entry_t data_entry;
  void* data_ctx;
  int expected;
  h2_atomic_uint_t entered, rejected, destroyed, callbacks, wire_destroyed,
      opened, writes;
  h2_atomic_bool_t gate, task_gate, fail_alloc, stop_entered, stop_exited;
  h2_atomic_uint_t sink_calls, sink_stops;
  bool hold_sink;
  unsigned hook_mode, hook_data_count, hook_seen;
  size_t hook_data_bytes;
  h2_atomic_uint_t hook_consumed, hook_delivered;
  h2_atomic_uint_t data_waits;
} stream_handoff_test_t;

static void stream_handoff_atomics_init(stream_handoff_test_t* test) {
  assert(h2_atomic_uint_init(&test->entered, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&test->rejected, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&test->destroyed, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&test->callbacks, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&test->wire_destroyed, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&test->opened, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&test->writes, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&test->gate, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&test->task_gate, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&test->fail_alloc, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&test->stop_entered, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&test->stop_exited, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&test->sink_calls, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&test->sink_stops, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&test->hook_consumed, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&test->hook_delivered, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&test->data_waits, 0) == H2_ATOMIC_OK);
}

static stream_handoff_test_t* s_handoff;
static _Thread_local stream_handoff_test_t* s_data_wait_test;
static const char handoff_tag;

static h2_pal_result_t handoff_input(void* user, uint8_t* buffer,
                                     size_t capacity, size_t* out_read) {
  stream_handoff_test_t* test = user;
  (void)buffer;
  assert(test != NULL && out_read != NULL);
  const size_t remaining = test->upload - test->input_produced;
  *out_read = remaining < capacity ? remaining : capacity;
  test->input_produced += *out_read;
  return H2_PAL_OK;
}

static h2_pal_result_t handoff_output(void* user, const uint8_t* data,
                                      size_t length, size_t* out_written) {
  stream_handoff_test_t* test = user;
  assert(test != NULL && out_written != NULL);
  for (size_t i = 0u; i < length; ++i) assert(data[i] == 0x5a);
  test->output_consumed += length;
  *out_written = length;
  return H2_PAL_OK;
}

static void* handoff_alloc(void* user, size_t len) {
  stream_handoff_test_t* test = user;
  if (h2_atomic_exchange(&test->fail_alloc, false)) return NULL;
  return h2_pal_mem_alloc(test->base_allocator, len);
}
static void* handoff_realloc(void* user, void* ptr, size_t len) {
  return h2_pal_mem_realloc(((stream_handoff_test_t*)user)->base_allocator, ptr,
                            len);
}
static void handoff_free(void* user, void* ptr) {
  h2_pal_mem_free(((stream_handoff_test_t*)user)->base_allocator, ptr);
}

static int handoff_open(h2_gizclaw_client_t* client,
                        h2_gizclaw_rpc_method_t method,
                        h2_gizclaw_rpc_bytes_t payload, uint32_t timeout,
                        h2_gizclaw_rpc_stream_fn receive, void* user,
                        h2_gizclaw_rpc_request_t** out) {
  (void)client;
  assert(method == H2_GIZCLAW_RPC_ALL_SPEED_TEST_RUN && payload.len <= 1u &&
         timeout);
  const unsigned index = payload.len == 0u ? 0u : payload.data[0];
  assert(index < 2u);
  stream_handoff_test_t* test = s_handoff + index;
  test->owner = pthread_self();
  assert(!pthread_equal(test->owner, test->app));
  test->ingress = receive;
  test->ingress_user = user;
  *out = (h2_gizclaw_rpc_request_t*)test;
  h2_atomic_store(&test->opened, 1u);
  return H2_PAL_OK;
}
static int handoff_write(h2_gizclaw_rpc_request_t* request, const uint8_t* data,
                         size_t len) {
  stream_handoff_test_t* test = (stream_handoff_test_t*)request;
  assert(pthread_equal(pthread_self(), test->owner));
  assert(len != 0u && len <= H2_GIZCLAW_STREAM_INPUT_BYTES &&
         len <= test->upload - test->accepted);
  for (size_t i = 0u; i < len; ++i) assert(data[i] == 0u);
  test->accepted += len;
  h2_atomic_fetch_add(&test->writes, 1u);
  return H2_PAL_OK;
}
static int handoff_finish(h2_gizclaw_rpc_request_t* request) {
  stream_handoff_test_t* test = (stream_handoff_test_t*)request;
  assert(pthread_equal(pthread_self(), test->owner));
  assert(test->accepted == test->upload);
  return H2_PAL_OK;
}
static int handoff_result(h2_gizclaw_rpc_request_t* request,
                          h2_gizclaw_rpc_response_t* out) {
  stream_handoff_test_t* test = (stream_handoff_test_t*)request;
  assert(pthread_equal(pthread_self(), test->owner));
  memset(out, 0, sizeof(*out));
  if (test->mode == 12u && !h2_atomic_load(&test->gate))
    return H2_PAL_ERR_WOULD_BLOCK;
  uint8_t bytes[32768];
  memset(bytes, 0x5a, sizeof(bytes));
  h2_gizclaw_rpc_stream_event_t event = {0};
  if (test->next == 0u) {
    event.kind = H2_GIZCLAW_RPC_STREAM_RESPONSE;
    event.result_payload = (h2_gizclaw_rpc_bytes_t){bytes, 3u};
    event.error_message = (h2_gizclaw_rpc_bytes_t){bytes + 3u, 2u};
  } else if (test->next == 1u) {
    if (((test->mode >= 3u && test->mode <= 5u) || test->mode == 11u) &&
        h2_atomic_load(&test->entered) == 0u)
      return H2_PAL_ERR_WOULD_BLOCK;
    if (test->mode == 3u || test->mode == 11u)
      return H2_PAL_ERR_WOULD_BLOCK; /* Canceled while consumer is in flight. */
    event.kind = H2_GIZCLAW_RPC_STREAM_DATA;
    event.data = (h2_gizclaw_rpc_bytes_t){bytes, 257u};
    if (test->mode == 6u)
      event.data.len = 128u * 1024u + 1u; /* Reject without dereferencing. */
    if (test->mode == 4u || test->mode == 5u) {
      event.data.len = test->mode == 4u ? 0u : sizeof(bytes);
      int rc = H2_PAL_OK;
      for (unsigned i = 0; i < 65u && rc == H2_PAL_OK; ++i)
        rc = test->ingress(test->ingress_user, &event);
      assert(rc == H2_PAL_ERR_NO_SPACE);
      h2_atomic_store(&test->rejected, 1u);
      return rc;
    }
  } else if (test->next == 2u) {
    event.kind = H2_GIZCLAW_RPC_STREAM_EOS;
  } else {
    return H2_PAL_OK;
  }
  ++test->next;
  if (test->mode == 10u) h2_atomic_store(&test->fail_alloc, true);
  const int rc = test->ingress(test->ingress_user, &event);
  /* Ingress must own every view, even when the lane task is delayed. */
  memset(bytes, 0xa5, sizeof(bytes));
  return rc == H2_PAL_OK ? H2_PAL_ERR_WOULD_BLOCK : rc;
}
static void handoff_cancel(h2_gizclaw_rpc_request_t* request) {
  stream_handoff_test_t* test = (stream_handoff_test_t*)request;
  assert(pthread_equal(pthread_self(), test->owner));
}
static void handoff_wire_destroy(h2_gizclaw_rpc_request_t* request) {
  handoff_cancel(request);
  h2_atomic_fetch_add(&((stream_handoff_test_t*)request)->wire_destroyed, 1u);
}
static int handoff_consume(void* user,
                           const h2_gizclaw_rpc_stream_event_t* event) {
  stream_handoff_test_t* test = user;
  assert(!pthread_equal(pthread_self(), test->app));
  assert(!pthread_equal(pthread_self(), test->owner));
  if (test->frames == 0u)
    test->consumer = pthread_self();
  else
    assert(pthread_equal(pthread_self(), test->consumer));
  assert(h2_atomic_load(&test->destroyed) == 0u);
  assert(event->input_finished && event->input_bytes == test->upload);
  if (test->frames++ == 0u) {
    assert(event->kind == H2_GIZCLAW_RPC_STREAM_RESPONSE);
    h2_atomic_store(&test->entered, 1u);
    if ((test->mode >= 3u && test->mode <= 5u) || test->mode == 11u) {
      uint64_t start = 0u, now = 0u;
      assert(h2_pal_time_get_monotonic_ms(h2_desktop_platform_time_api(),
                                          &start) == H2_PAL_OK);
      while (!h2_atomic_load(&test->gate)) {
        assert(h2_pal_time_get_monotonic_ms(h2_desktop_platform_time_api(),
                                            &now) == H2_PAL_OK);
        assert(now - start < 2000u);
        sched_yield();
      }
    }
    assert(event->result_payload.len == 3u && event->error_message.len == 2u);
    for (size_t i = 0u; i < 3u; ++i)
      assert(event->result_payload.data[i] == 0x5a);
    for (size_t i = 0u; i < 2u; ++i)
      assert(event->error_message.data[i] == 0x5a);
  } else if (event->kind == H2_GIZCLAW_RPC_STREAM_DATA) {
    assert(event->data.len == 257u);
    for (size_t i = 0; i < event->data.len; ++i)
      assert(event->data.data[i] == 0x5a);
    if (test->mode == 1u) return H2_PAL_ERR_FORMAT;
    if (test->mode == 2u) return H2_PAL_ERR_WOULD_BLOCK;
    if (test->mode == 7u) return 1;
  } else {
    assert(event->kind == H2_GIZCLAW_RPC_STREAM_EOS && test->frames == 3u);
  }
  return H2_PAL_OK;
}
static void handoff_destroy(void* user) {
  stream_handoff_test_t* test = user;
  h2_atomic_fetch_add(&test->destroyed, 1u);
}
static void handoff_gated_data_task(void* user) {
  stream_handoff_test_t* test = user;
  uint64_t start = 0u, now = 0u;
  assert(h2_pal_time_get_monotonic_ms(h2_desktop_platform_time_api(), &start) ==
         H2_PAL_OK);
  while (!h2_atomic_load(&test->task_gate)) {
    assert(h2_pal_time_get_monotonic_ms(h2_desktop_platform_time_api(), &now) ==
           H2_PAL_OK);
    assert(now - start < 2000u);
    sched_yield();
  }
  s_data_wait_test = test;
  test->data_entry(test->data_ctx);
  s_data_wait_test = NULL;
}
static h2_pal_result_t handoff_wait_cond(void* user, h2_pal_cond_t* cond,
                                         h2_pal_mutex_t* mutex,
                                         uint32_t timeout) {
  (void)user;
  if (s_data_wait_test != NULL) {
    assert(timeout == 1u);
    const h2_gizclaw_stream_lane_t lane = s_data_wait_test->upload != 0u
                                              ? H2_GIZCLAW_STREAM_DATA_UPLINK
                                              : H2_GIZCLAW_STREAM_DATA_DOWNLINK;
    assert(
        !h2_gizclaw_req_data_ready_internal(s_data_wait_test->service, lane));
    h2_atomic_fetch_add(&s_data_wait_test->data_waits, 1u);
  }
  return h2_pal_cond_wait(h2_desktop_platform_sync_api(), cond, mutex, timeout);
}
static int handoff_start_task(void* user, const h2_pal_task_options_t* options,
                              h2_pal_task_entry_t entry, void* ctx,
                              h2_pal_task_t** out) {
  stream_handoff_test_t* test = user;
  const char* target =
      test->upload != 0u ? "$gizclaw/data-up" : "$gizclaw/data-down";
  if (strcmp(options->name, target) == 0) {
    test->data_entry = entry;
    test->data_ctx = ctx;
    return h2_pal_task_start(h2_desktop_platform_task_api(), options,
                             handoff_gated_data_task, test, out);
  }
  return h2_pal_task_start(h2_desktop_platform_task_api(), options, entry, ctx,
                           out);
}
static int handoff_join_task(void* user, h2_pal_task_t* task) {
  (void)user;
  return h2_pal_task_join(h2_desktop_platform_task_api(), task);
}
static void* handoff_stop_service(void* user) {
  stream_handoff_test_t* test = user;
  h2_atomic_store(&test->stop_entered, true);
  test->stop_result = h2_gizclaw_service_stop(test->service);
  h2_atomic_store(&test->stop_exited, true);
  return NULL;
}
static void test_stream_data_task_handoff(void) {
  const h2_gizclaw_async_rpc_ops_t ops = {.start_stream = handoff_open,
                                          .finish_write = handoff_finish,
                                          .write = handoff_write,
                                          .result = handoff_result,
                                          .cancel = handoff_cancel,
                                          .destroy = handoff_wire_destroy};
  for (unsigned mode = 0; mode < 14u; ++mode) {
    if (mode == 2u || mode == 4u || mode == 5u || mode == 6u || mode == 10u)
      continue; /* Covered by the fixed-ring backpressure tests below. */
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    stream_handoff_test_t test = {
        .app = pthread_self(),
        .mode = mode,
        .upload =
            mode == 9u || mode == 12u ? H2_GIZCLAW_STREAM_INPUT_BYTES + 3u : 0u,
        .service = service,
        .base_allocator = service->client_config.allocator,
        .expected = mode == 1u                 ? H2_PAL_ERR_FORMAT
                    : mode == 2u || mode == 7u ? H2_PAL_ERR_IO
                    : mode == 3u || mode == 11u || mode == 13u
                        ? H2_PAL_ERR_CLOSED
                    : mode == 10u              ? H2_PAL_ERR_NO_MEMORY
                    : mode >= 4u && mode <= 6u ? H2_PAL_ERR_NO_SPACE
                                               : H2_PAL_OK};
    stream_handoff_atomics_init(&test);
    s_handoff = &test;
    const h2_pal_mem_vtable_t mem_vtable = {.alloc = handoff_alloc,
                                            .realloc = handoff_realloc,
                                            .free = handoff_free};
    const h2_pal_mem_api_t allocator = {.vtable = &mem_vtable, .user = &test};
    if (mode == 10u) service->client_config.allocator = &allocator;
    const h2_pal_task_vtable_t tasks = {.start = handoff_start_task,
                                        .join = handoff_join_task};
    const h2_pal_task_api_t task_api = {.vtable = &tasks, .user = &test};
    if (mode == 9u || mode >= 12u) service->config.task = &task_api;
    const h2_pal_sync_api_t* base_sync = h2_desktop_platform_sync_api();
    h2_pal_sync_vtable_t sync_vtable = *base_sync->vtable;
    sync_vtable.wait_cond = handoff_wait_cond;
    const h2_pal_sync_api_t sync_api = {.vtable = &sync_vtable,
                                        .user = base_sync->user};
    if (mode == 12u) {
      service->config.sync = &sync_api;
      h2_atomic_store(&test.task_gate, true);
    }
    h2_gizclaw_async_rpc_test_set_ops(&ops);
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_stream_internal(
               service, 1u, H2_GIZCLAW_RPC_ALL_SPEED_TEST_RUN, &handoff_tag,
               (h2_gizclaw_rpc_bytes_t){0}, 1234u, test.upload, handoff_consume,
               handoff_destroy, &test, &request) == H2_PAL_OK);
    if (mode == 8u) {
      h2_gizclaw_req_release(request); /* CREATED: no task or wire access. */
      assert(h2_atomic_load(&test.destroyed) == 1u && test.next == 0u);
    } else {
      assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
      if (mode == 12u) wait_for_count(&test.data_waits, 1u);
      assert(h2_gizclaw_req_do(
                 request, &test, test.upload != 0u ? handoff_input : NULL,
                 test.upload == 0u ? handoff_output : NULL, NULL) == H2_PAL_OK);
      if (mode == 9u) {
        wait_for_count(&test.opened, 1u);
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 10u);
        assert(h2_atomic_load(&test.writes) == 0u);
        assert(h2_gizclaw_req_wait(request, 0u) == H2_PAL_ERR_TIMEOUT);
        h2_atomic_store(&test.task_gate, true);
      }
      if (mode == 13u) {
        /* Cancel a queued request before the data worker ever starts. */
        bool queued = false;
        for (unsigned i = 0u; i < 2000u && !queued; ++i) {
          assert(h2_pal_mutex_lock(service->config.sync, service->mutex) ==
                 H2_PAL_OK);
          queued = (void*)service->data_downlink_stream == (void*)request &&
                   h2_gizclaw_req_data_ready_internal(
                       service, H2_GIZCLAW_STREAM_DATA_DOWNLINK);
          assert(h2_pal_mutex_unlock(service->config.sync, service->mutex) ==
                 H2_PAL_OK);
          if (!queued) h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
        }
        assert(queued);
        assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
      }
      if (mode == 12u) {
        wait_for_count(&test.writes, 2u);
        wait_for_count(&test.data_waits, 2u);
        /* Keep a live RPC without runnable data. No timed data-worker poll
         * is permitted, even while the network owner still polls its SDK. */
        assert(h2_gizclaw_req_wait(request, 20u) == H2_PAL_ERR_TIMEOUT);
        h2_atomic_store(&test.gate, true);
      }
      pthread_t stopper;
      if ((mode >= 3u && mode <= 5u) || mode == 11u) {
        wait_for_count(&test.entered, 1u);
        if (mode == 3u)
          assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
        else if (mode != 11u)
          wait_for_count(&test.rejected, 1u);
        if (mode == 11u) {
          assert(pthread_create(&stopper, NULL, handoff_stop_service, &test) ==
                 0);
          while (!h2_atomic_load(&test.stop_entered)) sched_yield();
          h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 10u);
          assert(!h2_atomic_load(&test.stop_exited));
        }
        assert(h2_gizclaw_req_wait(request, 0u) == H2_PAL_ERR_TIMEOUT);
        h2_gizclaw_req_release(request);
        request = NULL;
        assert(h2_atomic_load(&test.destroyed) == 0u);
        h2_atomic_store(&test.gate, true);
        if (mode == 11u) {
          assert(pthread_join(stopper, NULL) == 0);
          assert(test.stop_result == H2_PAL_OK &&
                 h2_atomic_load(&test.stop_exited));
        }
      } else {
        assert(app_wait_request(service, request) == test.expected);
        assert(h2_atomic_load(&test.callbacks) == 0u);
        h2_gizclaw_req_release(request);
        request = NULL;
      }
      wait_for_count(&test.wire_destroyed, 1u);
      if (mode == 12u) wait_for_count(&test.data_waits, 2u);
      if (mode == 13u) {
        assert(test.frames == 0u);
        assert(h2_pal_mutex_lock(service->config.sync, service->mutex) ==
               H2_PAL_OK);
        assert(service->data_downlink_stream == NULL &&
               !h2_gizclaw_req_data_ready_internal(
                   service, H2_GIZCLAW_STREAM_DATA_DOWNLINK));
        assert(h2_pal_mutex_unlock(service->config.sync, service->mutex) ==
               H2_PAL_OK);
        h2_atomic_store(&test.task_gate, true);
      }
      wait_for_count(&test.destroyed, 1u);
      if (mode == 0u) assert(test.frames == 3u);
      if (mode == 9u || mode == 12u)
        assert(h2_atomic_load(&test.writes) == 2u &&
               test.accepted == test.upload);
    }
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(service->audio_uplink_stream == NULL &&
           service->audio_downlink_stream == NULL &&
           service->data_uplink_stream == NULL &&
           service->data_downlink_stream == NULL &&
           service->data_uplink_task == NULL &&
           service->data_downlink_task == NULL);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    h2_gizclaw_async_rpc_test_set_ops(NULL);
  }
}

static void handoff_sink_received(void* user, h2_gizclaw_req_t* request) {
  stream_handoff_test_t* test = user;
  assert(request != NULL && test->frames == 3u);
  assert(!pthread_equal(pthread_self(), test->app));
  assert(!pthread_equal(pthread_self(), test->owner));
  assert(h2_atomic_fetch_add(&test->sink_calls, 1u) == 0u);
  while (test->hold_sink && !h2_atomic_load(&test->gate)) sched_yield();
  assert(h2_atomic_load(&test->destroyed) == 0u);
}

static void handoff_sink_stop(void* user) {
  stream_handoff_test_t* test = user;
  assert(pthread_equal(pthread_self(), test->owner));
  assert(h2_atomic_fetch_add(&test->sink_stops, 1u) == 0u);
}

static void test_stream_sink_one_shot(void) {
  const h2_gizclaw_async_rpc_ops_t ops = {.start_stream = handoff_open,
                                          .write = handoff_write,
                                          .finish_write = handoff_finish,
                                          .result = handoff_result,
                                          .cancel = handoff_cancel,
                                          .destroy = handoff_wire_destroy};
  for (unsigned mode = 0; mode < 4u; ++mode) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    stream_handoff_test_t test = {.service = service,
                                  .app = pthread_self(),
                                  .hold_sink = mode >= 2u,
                                  .expected = mode == 0u   ? H2_PAL_OK
                                              : mode == 1u ? H2_PAL_ERR_IO
                                                           : H2_PAL_ERR_CLOSED};
    stream_handoff_atomics_init(&test);
    s_handoff = &test;
    h2_gizclaw_async_rpc_test_set_ops(&ops);
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_sink_stream_internal(
               service, 1u, H2_GIZCLAW_RPC_ALL_SPEED_TEST_RUN, &handoff_tag,
               (h2_gizclaw_rpc_bytes_t){0}, 1234u, handoff_consume,
               handoff_sink_received, NULL, handoff_sink_stop, handoff_destroy,
               &test, true, &request) == H2_PAL_OK);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, &test, NULL, handoff_output, NULL) ==
           H2_PAL_OK);
    wait_for_count(&test.sink_calls, 1u);
    /* Network EOS and consumer notification alone do not finish the request.
     * A pending sink is not called again on subsequent network iterations. */
    assert(h2_gizclaw_req_wait(request, 20u) == H2_PAL_ERR_TIMEOUT);
    assert(h2_atomic_load(&test.sink_calls) == 1u);
    pthread_t stopper;
    if (mode < 2u) {
      h2_gizclaw_req_sink_done_internal(request, test.expected);
      /* Duplicate completion cannot replace the first published result. */
      h2_gizclaw_req_sink_done_internal(request, H2_PAL_ERR_FORMAT);
      assert(h2_gizclaw_req_wait(request, 2000u) == test.expected);
    } else {
      if (mode == 2u)
        assert(h2_gizclaw_req_cancel(request) == H2_PAL_OK);
      else {
        assert(pthread_create(&stopper, NULL, handoff_stop_service, &test) ==
               0);
        while (!h2_atomic_load(&test.stop_entered)) sched_yield();
      }
      assert(h2_gizclaw_req_wait(request, 20u) == H2_PAL_ERR_TIMEOUT);
      assert(h2_atomic_load(&test.sink_stops) == 0u);
      assert(!h2_atomic_load(&test.stop_exited));
    }
    h2_gizclaw_req_release(request);
    h2_atomic_store(&test.gate, true);
    if (mode == 3u) {
      assert(pthread_join(stopper, NULL) == 0 && test.stop_result == H2_PAL_OK);
    }
    wait_for_count(&test.wire_destroyed, 1u);
    /* The wire is destroyed by the operation's finish hook; the sink context
     * is destroyed only when the execution reference is retired afterwards. */
    wait_for_count(&test.destroyed, 1u);
    assert(h2_atomic_load(&test.sink_calls) == 1u);
    assert(h2_atomic_load(&test.sink_stops) == 1u);
    assert(h2_atomic_load(&test.destroyed) == 1u);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    h2_gizclaw_async_rpc_test_set_ops(NULL);
  }
}

static int hook_result(h2_gizclaw_rpc_request_t* request,
                       h2_gizclaw_rpc_response_t* out) {
  stream_handoff_test_t* test = (stream_handoff_test_t*)request;
  assert(pthread_equal(pthread_self(), test->owner));
  memset(out, 0, sizeof(*out));
  /* Keep the lane task caught up so queue-limit tests isolate the application
   * backlog, not the independent ingress queue. */
  if (h2_atomic_load(&test->hook_consumed) < test->next ||
      ((test->hook_mode == 6u || test->hook_mode == 7u) && test->next == 1u) ||
      /* This success scenario paces its producer, exercising credit reuse
       * without assuming OS scheduling will keep the app ahead of a burst. */
      (test->hook_mode == 5u &&
       test->next > h2_atomic_load(&test->hook_delivered) + 8u) ||
      (test->hook_mode == 8u && test->next == 1u &&
       !h2_atomic_load(&test->gate)))
    return H2_PAL_ERR_WOULD_BLOCK;
  if (test->next > test->hook_data_count + 1u) return H2_PAL_OK;
  uint8_t bytes[32768];
  memset(bytes, 0x5a, sizeof(bytes));
  h2_gizclaw_rpc_stream_event_t event = {0};
  if (test->next == 0u) {
    event.kind = H2_GIZCLAW_RPC_STREAM_RESPONSE;
    event.result_payload = (h2_gizclaw_rpc_bytes_t){bytes, 3u};
    event.error_message = (h2_gizclaw_rpc_bytes_t){bytes + 3u, 2u};
  } else if (test->next <= test->hook_data_count) {
    event.kind = H2_GIZCLAW_RPC_STREAM_DATA;
    event.data = (h2_gizclaw_rpc_bytes_t){bytes, test->hook_data_bytes};
  } else {
    event.kind = H2_GIZCLAW_RPC_STREAM_EOS;
  }
  ++test->next;
  int rc = test->ingress(test->ingress_user, &event);
  memset(bytes, 0xa5, sizeof(bytes));
  return rc == H2_PAL_OK ? H2_PAL_ERR_WOULD_BLOCK : rc;
}

static int hook_consume(void* user,
                        const h2_gizclaw_rpc_stream_event_t* event) {
  stream_handoff_test_t* test = user;
  assert(!pthread_equal(pthread_self(), test->app));
  assert(!pthread_equal(pthread_self(), test->owner));
  h2_gizclaw_rpc_bytes_t payload = event->kind == H2_GIZCLAW_RPC_STREAM_DATA
                                       ? event->data
                                       : event->result_payload;
  for (size_t i = 0; i < payload.len; ++i) assert(payload.data[i] == 0x5a);
  h2_atomic_fetch_add(&test->hook_consumed, 1u);
  return H2_PAL_OK;
}

static __attribute__((unused)) void test_stream_app_hooks(void) {
  const h2_gizclaw_async_rpc_ops_t ops = {.start_stream = handoff_open,
                                          .finish_write = handoff_finish,
                                          .result = hook_result,
                                          .cancel = handoff_cancel,
                                          .destroy = handoff_wire_destroy};
  for (unsigned mode = 0u; mode < 9u; ++mode) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_profile_service(&env);
    stream_handoff_test_t test = {
        .service = service,
        .app = pthread_self(),
        .hook_mode = mode,
        .hook_data_count =
            mode == 2u || mode == 4u || mode == 5u || mode == 8u ? 80u : 5u,
        .hook_data_bytes = mode == 2u || mode == 8u   ? 0u
                           : mode == 3u || mode == 4u ? 32768u
                                                      : 257u,
        .expected = mode == 2u || mode == 3u || mode == 8u ? H2_PAL_ERR_NO_SPACE
                    : mode >= 6u                           ? H2_PAL_ERR_CLOSED
                                                           : H2_PAL_OK};
    stream_handoff_atomics_init(&test);
    s_handoff = &test;
    h2_gizclaw_async_rpc_test_set_ops(&ops);
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_stream_internal(
               service, 1u, H2_GIZCLAW_RPC_ALL_SPEED_TEST_RUN, &handoff_tag,
               (h2_gizclaw_rpc_bytes_t){0}, 1234u, 0u, hook_consume,
               handoff_destroy, &test, &request) == H2_PAL_OK);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    if (mode < 5u) {
      /* Terminal wait never requires app dispatch, even with queued hooks. */
      assert(h2_gizclaw_req_wait(request, 2000u) == test.expected);
      assert(test.hook_seen == 0u && h2_atomic_load(&test.callbacks) == 0u);
      h2_gizclaw_req_release(request);
      request = NULL;
      assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
      if (mode != 4u)
        assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_INVALID_STATE);
    }
    if (mode != 4u) {
      for (unsigned n = 0; n < 2000u && !h2_atomic_load(&test.callbacks); ++n) {
        size_t count = 0u;
        assert(h2_gizclaw_service_poll(service, 1u, &count) == H2_PAL_OK);
        assert(count <= 1u);
        h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
      }
      assert(h2_atomic_load(&test.callbacks) == 1u);
      assert(test.hook_seen == (mode == 2u || mode == 8u ? 64u
                                : mode == 3u             ? 4u
                                : mode >= 6u ? 1u
                                             : test.hook_data_count + 2u));
    }
    h2_gizclaw_req_release(request);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_atomic_load(&test.destroyed) == 1u);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

static void test_stream_data_task_parallel_requests(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  stream_handoff_test_t pair[2] = {{.app = pthread_self()},
                                   {.app = pthread_self(), .upload = 4099u}};
  for (size_t i = 0u; i < 2u; ++i) stream_handoff_atomics_init(&pair[i]);
  s_handoff = pair;
  const h2_gizclaw_async_rpc_ops_t ops = {.start_stream = handoff_open,
                                          .write = handoff_write,
                                          .finish_write = handoff_finish,
                                          .result = handoff_result,
                                          .cancel = handoff_cancel,
                                          .destroy = handoff_wire_destroy};
  h2_gizclaw_async_rpc_test_set_ops(&ops);
  h2_atomic_store(&env.connect_gate, false);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_req_t* requests[2] = {0};
  for (uint8_t i = 0u; i < 2u; ++i) {
    assert(h2_gizclaw_req_create_stream_internal(
               service, i, H2_GIZCLAW_RPC_ALL_SPEED_TEST_RUN, &handoff_tag,
               (h2_gizclaw_rpc_bytes_t){&i, 1u}, 1234u, pair[i].upload,
               handoff_consume, handoff_destroy, &pair[i],
               &requests[i]) == H2_PAL_OK);
    assert(h2_gizclaw_req_do(requests[i], &pair[i],
                             pair[i].upload != 0u ? handoff_input : NULL,
                             pair[i].upload == 0u ? handoff_output : NULL,
                             NULL) == H2_PAL_OK);
  }
  /* Uplink and downlink are independent active slots. A second request in the
   * same direction is rejected immediately; it is never queued behind one. */
  stream_handoff_test_t conflicts[2] = {
      {.app = pthread_self()}, {.app = pthread_self(), .upload = 4099u}};
  for (size_t i = 0u; i < 2u; ++i) stream_handoff_atomics_init(&conflicts[i]);
  for (uint8_t i = 0u; i < 2u; ++i) {
    h2_gizclaw_req_t* conflict = NULL;
    assert(h2_gizclaw_req_create_stream_internal(
               service, i + 2u, H2_GIZCLAW_RPC_ALL_SPEED_TEST_RUN, &handoff_tag,
               (h2_gizclaw_rpc_bytes_t){&i, 1u}, 1234u, conflicts[i].upload,
               handoff_consume, handoff_destroy, &conflicts[i],
               &conflict) == H2_PAL_OK);
    assert(h2_gizclaw_req_do(conflict, &conflicts[i],
                             conflicts[i].upload != 0u ? handoff_input : NULL,
                             conflicts[i].upload == 0u ? handoff_output : NULL,
                             NULL) == H2_PAL_ERR_BUSY);
    assert(h2_gizclaw_req_wait(conflict, 0u) == H2_PAL_ERR_INVALID_STATE);
    h2_gizclaw_req_release(conflict);
    assert(h2_atomic_load(&conflicts[i].destroyed) == 1u);
  }
  h2_atomic_store(&env.connect_gate, true);
  for (unsigned i = 0u; i < 2u; ++i) {
    assert(app_wait_request(service, requests[i]) == H2_PAL_OK);
    h2_gizclaw_req_release(requests[i]);
  }
  for (unsigned i = 0u; i < 2u; ++i) {
    wait_for_count(&pair[i].destroyed, 1u);
    assert(pair[i].frames == 3u && pair[i].accepted == pair[i].upload);
    assert(h2_atomic_load(&pair[i].destroyed) == 1u);
    assert(h2_atomic_load(&pair[i].wire_destroyed) == 1u);
  }
  /* Protocol calls share the sole network owner, while data consumption is
   * independently owned by the two directional Random tasks. */
  assert(pthread_equal(pair[0].owner, pair[1].owner));
  assert(!pthread_equal(pair[0].consumer, pair[1].consumer));
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(service->audio_uplink_stream == NULL &&
         service->audio_downlink_stream == NULL &&
         service->data_uplink_stream == NULL &&
         service->data_downlink_stream == NULL);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_async_rpc_test_set_ops(NULL);
}

static void test_rejected_stream_submission_releases_lane(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 1u);
  h2_atomic_store(&env.event_emitted, true);
  h2_atomic_store(&env.connect_gate, false);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);

  h2_gizclaw_operation_t* blocker = NULL;
  assert(submit_test_operation(service, 1u, run_immediate, record_completion,
                               &env, &blocker) == H2_PAL_OK);

  stream_handoff_test_t test = {.app = pthread_self()};
  stream_handoff_atomics_init(&test);
  s_handoff = &test;
  const h2_gizclaw_async_rpc_ops_t ops = {
      .start_stream = handoff_open,
      .finish_write = handoff_finish,
      .result = handoff_result,
      .cancel = handoff_cancel,
      .destroy = handoff_wire_destroy,
  };
  h2_gizclaw_async_rpc_test_set_ops(&ops);
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_stream_internal(
             service, 2u, H2_GIZCLAW_RPC_ALL_SPEED_TEST_RUN, &handoff_tag,
             (h2_gizclaw_rpc_bytes_t){0}, 1234u, 0u, handoff_consume,
             handoff_destroy, &test, &request) == H2_PAL_OK);
  assert(h2_gizclaw_req_do(request, &test, NULL, handoff_output, NULL) ==
         H2_PAL_ERR_WOULD_BLOCK);
  assert(service->data_downlink_stream == NULL);
  assert(h2_gizclaw_req_wait(request, 0u) == H2_PAL_ERR_INVALID_STATE);
  h2_gizclaw_req_release(request);
  assert(h2_atomic_load(&test.destroyed) == 1u);

  h2_atomic_store(&env.connect_gate, true);
  wait_until(&env, 1u, 0u, 0u);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  h2_gizclaw_async_rpc_test_set_ops(NULL);
}

static void test_diagnostics_public_invalid_arguments(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_profile_service(&env);
  const struct {
    size_t upload, download;
    uint32_t timeout;
    bool null_service;
  } invalid[] = {
      {1u, 1u, 1000u, true},
      {1u, 1u, 1000u, false},
      {0u, 0u, 1000u, false},
      {H2_GIZCLAW_SPEEDTEST_MAX_BYTES + 1u, 0u, 1000u, false},
      {0u, H2_GIZCLAW_SPEEDTEST_MAX_BYTES + 1u, 1000u, false},
      {1u, 0u, 0u, false},
      {0u, 1u, (uint32_t)INT32_MAX + 1u, false},
  };
  const h2_gizclaw_speedtest_result_t empty = {0};
  for (size_t i = 0u; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
    h2_gizclaw_service_t* owner = invalid[i].null_service ? NULL : service;
    h2_gizclaw_req_t* request = (void*)1;
    assert(h2_gizclaw_req_create_speedtest(
               owner, 1u, invalid[i].upload, invalid[i].download,
               invalid[i].timeout, &request) == H2_PAL_ERR_INVALID_ARG);
    assert(request == NULL);
    h2_gizclaw_speedtest_result_t result;
    memset(&result, 0xa5, sizeof(result));
    assert(h2_gizclaw_rpc_speedtest(owner, invalid[i].upload,
                                    invalid[i].download, invalid[i].timeout,
                                    &result) == H2_PAL_ERR_INVALID_ARG);
    assert(memcmp(&result, &empty, sizeof(result)) == 0);
  }
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_speedtest(service, 1u,
                                         H2_GIZCLAW_SPEEDTEST_MAX_BYTES, 0u,
                                         1000u, &request) == H2_PAL_OK);
  h2_gizclaw_req_release(request);  // Size validation does not send any bytes.
  assert(h2_gizclaw_req_create_speedtest(service, 1u, 0u,
                                         H2_GIZCLAW_SPEEDTEST_MAX_BYTES, 1000u,
                                         &request) == H2_PAL_OK);
  h2_gizclaw_req_release(request);
  assert(h2_gizclaw_req_create_speedtest(service, 1u, 1u, 1u, 1000u, NULL) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_rpc_speedtest(service, 1u, 1u, 1000u, NULL) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_resp_parse_speedtest(NULL, NULL) == H2_PAL_ERR_INVALID_ARG);
  h2_gizclaw_ping_result_t ping = {UINT64_MAX, INT64_MAX};
  assert(h2_gizclaw_rpc_ping(NULL, 1000u, &ping) == H2_PAL_ERR_INVALID_ARG);
  assert(ping.round_trip_ms == 0u && ping.server_time_ms == 0);
  request = (void*)1;
  assert(h2_gizclaw_req_create_ping(NULL, 1u, 1000u, &request) ==
         H2_PAL_ERR_INVALID_ARG);
  assert(request == NULL);
  assert(h2_gizclaw_rpc_peer_delete(NULL, 1000u) == H2_PAL_ERR_INVALID_ARG);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

typedef struct audio_interaction {
  h2_gizclaw_service_t* service;
  speech_wire_test_t* wire;
  h2_gizclaw_req_t* request;
  h2_atomic_uint_t phase;
  h2_atomic_bool_t start;
  h2_pal_result_t result;
} audio_interaction_t;

static void audio_interaction_atomics_init(audio_interaction_t* value) {
  assert(h2_atomic_uint_init(&value->phase, 0) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&value->start, 0) == H2_ATOMIC_OK);
}

static void* audio_request_task(void* user) {
  audio_interaction_t* interaction = user;
  assert(h2_gizclaw_req_do(interaction->request, NULL, NULL, NULL, NULL) ==
         H2_PAL_OK);
  h2_atomic_store(&interaction->phase, 1u);
  while (!h2_atomic_load(&interaction->start))
    assert(h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u) ==
           H2_PAL_OK);
  assert(speech_audio_start(interaction->wire) == H2_PAL_OK);
  h2_atomic_store(&interaction->phase, 2u);
  interaction->result = h2_gizclaw_req_wait(interaction->request, 2000u);
  return NULL;
}

static void test_asr_from_owned_pcm_track(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 4u);
  h2_atomic_store(&env.event_emitted, true);
  speech_wire_test_t wire = {.service = service, .app_thread = pthread_self()};
  speech_wire_test_atomics_init(&wire);
  s_speech = &wire;
  h2_gizclaw_async_rpc_test_set_ops(&speech_test_ops);
  h2_gizclaw_track_t* track = NULL;
  const h2_gizclaw_pcm_track_config_t config = {
      .allocator = service->client_config.allocator,
      .uplink_capacity = 2048u,
      .downlink_capacity = 1024u};
  assert(h2_gizclaw_pcm_track_create(&config, &track) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
  uint8_t input[1346];
  for (size_t i = 0u; i < sizeof(input); ++i) input[i] = (uint8_t)i;
  const uint8_t stale[2] = {0xff, 0xee};
  assert(h2_gizclaw_pcm_track_write(track, stale, sizeof(stale)) == H2_PAL_OK);
  /* The boundary server expects exactly the samples supplied by the mic pump.
   */
  h2_atomic_store(&wire.captured_bytes, sizeof(input));
  const h2_gizclaw_speech_transcribe_options_t options = {
      .model_name = {"asr", 3u}, .content_type = {"audio/pcm", 9u}};
  h2_gizclaw_req_t* request = NULL;
  assert(h2_gizclaw_req_create_speech_transcribe(service, 42u, &options, 2000u,
                                                 &request) == H2_PAL_OK);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  audio_interaction_t interaction = {
      .service = service, .wire = &wire, .request = request};
  audio_interaction_atomics_init(&interaction);
  pthread_t request_task;
  assert(pthread_create(&request_task, NULL, audio_request_task,
                        &interaction) == 0);
  wait_for_count(&interaction.phase, 1u);
  assert(h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 50u) ==
         H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_pending_internal(track) == sizeof(stale));
  assert(wire.bytes_len == 0u); /* do alone never opens the microphone. */
  assert(h2_gizclaw_service_audio_end(service) == H2_PAL_ERR_INVALID_STATE);
  h2_atomic_store(&interaction.start, true);
  wait_for_count(&interaction.phase, 2u);
  assert(h2_gizclaw_pcm_track_write(track, input, sizeof(input)) == H2_PAL_OK);
  assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
  /* Finish freezes the accepted prefix, including an incomplete final frame.
   * Later writes must neither extend this request nor be consumed by it. */
  const uint8_t later[640] = {0x73};
  assert(h2_gizclaw_pcm_track_write(track, later, sizeof(later)) == H2_PAL_OK);
  assert(h2_gizclaw_service_audio_end(service) == H2_PAL_OK);
  assert(pthread_join(request_task, NULL) == 0);
  assert(interaction.result == H2_PAL_OK);
  assert(wire.bytes_len == sizeof(input) &&
         memcmp(wire.bytes, input, sizeof(input)) == 0 && wire.finished);
  uint8_t storage_bytes[64];
  h2_gizclaw_resp_storage_t storage = {storage_bytes, sizeof(storage_bytes),
                                       0u};
  h2_gizclaw_speech_transcribe_response_t response = {0};
  assert(h2_gizclaw_resp_parse_speech_transcribe(request, &storage,
                                                 &response) == H2_PAL_OK);
  assert(response.transcript.len == 5u &&
         memcmp(response.transcript.data, "hello", 5u) == 0);
  h2_gizclaw_req_release(request);
  uint8_t remaining[640];
  size_t remaining_len = 0u;
  assert(h2_gizclaw_service_pcm_read_internal(service, remaining,
                                              sizeof(remaining),
                                              &remaining_len) == H2_PAL_OK);
  assert(remaining_len == sizeof(later) &&
         memcmp(remaining, later, sizeof(later)) == 0);
  /* Request EOS does not close either PCM ring or enqueue an audio marker. */
  uint8_t sample[2];
  assert(h2_gizclaw_pcm_track_read(track, sample, sizeof(sample)) ==
         H2_PAL_ERR_WOULD_BLOCK);
  assert(h2_gizclaw_pcm_track_write(track, input, sizeof(input)) == H2_PAL_OK);
  assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
  h2_gizclaw_async_rpc_test_set_ops(NULL);
}

static void test_speech_adopts_capture_across_rounds(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 4u);
  h2_atomic_store(&env.event_emitted, true);
  h2_gizclaw_async_rpc_test_set_ops(&speech_test_ops);
  h2_gizclaw_track_t* track = NULL;
  h2_gizclaw_track_t* other = NULL;
  const h2_gizclaw_pcm_track_config_t config = {
      .allocator = service->client_config.allocator,
      .sync = service->config.sync,
      .uplink_capacity = 2048u,
      .downlink_capacity = 1024u};
  assert(h2_gizclaw_pcm_track_create(&config, &track) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_create(&config, &other) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
  const uint8_t poison[2] = {0xff, 0xee};
  h2_gizclaw_pcm_capture_id_t other_id = 0u;
  assert(h2_gizclaw_pcm_capture_begin(other, &other_id) == H2_PAL_OK);
  capture_pcm(other, other_id, poison, sizeof(poison));
  assert(h2_gizclaw_pcm_capture_end(other, other_id) == H2_PAL_OK);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_pcm_capture_id_t previous_id = 0u;
  for (unsigned round = 0u; round < 2u; ++round) {
    speech_wire_test_t wire = {.service = service,
                               .app_thread = pthread_self()};
    speech_wire_test_atomics_init(&wire);
    s_speech = &wire;
    uint8_t pcm[1346];
    for (size_t i = 0u; i < sizeof(pcm); ++i)
      pcm[i] = (uint8_t)(i + round * 37u);
    assert(h2_gizclaw_pcm_track_write(track, poison, sizeof(poison)) ==
           H2_PAL_OK);
    h2_gizclaw_pcm_capture_id_t id = 0u;
    assert(h2_gizclaw_pcm_capture_begin(track, &id) == H2_PAL_OK);
    assert(id != 0u && id != previous_id);
    const size_t prefix = round == 0u ? sizeof(pcm) : 1280u;
    capture_pcm(track, id, pcm, prefix);
    if (round != 0u)
      assert(h2_gizclaw_pcm_capture_frame_acquire(track, id) == H2_PAL_OK);
    assert(h2_gizclaw_pcm_capture_end(track, id) == H2_PAL_OK);
    assert(capture_snapshot(track, id).state ==
           (round == 0u ? H2_GIZCLAW_PCM_CAPTURE_FROZEN
                        : H2_GIZCLAW_PCM_CAPTURE_STOPPING));
    h2_atomic_store(&wire.captured_bytes, sizeof(pcm));
    const h2_gizclaw_speech_transcribe_options_t options = {
        .model_name = {"asr", 3u}, .content_type = {"audio/pcm", 9u}};
    h2_gizclaw_req_t* request = NULL;
    assert(h2_gizclaw_req_create_speech_transcribe(
               service, 42u + round, &options, 2000u, &request) == H2_PAL_OK);
    assert(h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL) == H2_PAL_OK);
    assert(h2_gizclaw_service_audio_adopt(service, NULL, id) ==
           H2_PAL_ERR_INVALID_ARG);
    assert(h2_gizclaw_service_audio_adopt(service, track, 0u) ==
           H2_PAL_ERR_INVALID_ARG);
    /* Other Track IDs may be numerically equal: identity is Track-scoped. */
    assert(h2_gizclaw_service_audio_adopt(service, other, other_id) ==
           H2_PAL_ERR_INVALID_STATE);
    assert(!capture_snapshot(other, other_id).adopted &&
           capture_snapshot(other, other_id).pending_bytes == sizeof(poison));
    if (previous_id != 0u) {
      assert(h2_gizclaw_service_audio_adopt(service, track, previous_id) ==
             H2_PAL_ERR_NOT_FOUND);
      assert(capture_snapshot(track, id).producer_busy);
      assert(!capture_snapshot(track, id).adopted &&
             capture_snapshot(track, id).pending_bytes == prefix);
    }
    assert(h2_gizclaw_service_audio_adopt(service, track, id) == H2_PAL_OK);
    h2_atomic_store(&wire.audio_started, true);
    if (round != 0u) {
      wait_for_count(&wire.uploaded_bytes, (unsigned)prefix);
      assert(h2_gizclaw_req_wait(request, 0u) == H2_PAL_ERR_TIMEOUT);
      assert(capture_snapshot(track, id).state ==
             H2_GIZCLAW_PCM_CAPTURE_STOPPING);
      assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_ERR_BUSY);
      assert(h2_gizclaw_pcm_capture_frame_submit(track, id, pcm + prefix,
                                                 sizeof(pcm) - prefix,
                                                 H2_PAL_OK) == H2_PAL_OK);
    }
    assert(h2_gizclaw_req_wait(request, 2000u) == H2_PAL_OK);
    wait_for_count(&wire.destroys, 1u);
    assert(wire.finished && wire.bytes_len == sizeof(pcm));
    assert(memcmp(wire.bytes, pcm, sizeof(pcm)) == 0);
    uint8_t storage_bytes[64];
    h2_gizclaw_resp_storage_t storage = {storage_bytes, sizeof(storage_bytes),
                                         0u};
    h2_gizclaw_speech_transcribe_response_t response = {0};
    assert(h2_gizclaw_resp_parse_speech_transcribe(request, &storage,
                                                   &response) == H2_PAL_OK);
    assert(response.transcript.len == 5u &&
           memcmp(response.transcript.data, "hello", 5u) == 0);
    h2_gizclaw_req_release(request);
    for (unsigned spins = 0u;
         spins < 2000u && capture_snapshot(track, id).consumer_busy; ++spins)
      h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u);
    const h2_gizclaw_pcm_capture_snapshot_t finished =
        capture_snapshot(track, id);
    assert(finished.state == H2_GIZCLAW_PCM_CAPTURE_DONE &&
           finished.captured_bytes == sizeof(pcm) &&
           finished.pending_bytes == 0u && !finished.consumer_busy &&
           !finished.producer_busy);
    previous_id = id;
  }
  assert(h2_gizclaw_pcm_capture_discard(other, other_id) == H2_PAL_OK);
  assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_destroy(&other) == H2_PAL_OK);
  h2_gizclaw_async_rpc_test_set_ops(NULL);
  s_speech = NULL;
}

static void test_capture_producer_lease_blocks_track_unset(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 2u);
  h2_gizclaw_track_t* track = NULL;
  const h2_gizclaw_pcm_track_config_t config = {
      .allocator = service->client_config.allocator,
      .sync = service->config.sync};
  assert(h2_gizclaw_pcm_track_create(&config, &track) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
  h2_gizclaw_pcm_capture_id_t id = 0u;
  assert(h2_gizclaw_pcm_capture_begin(track, &id) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_capture_frame_acquire(track, id) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_capture_end(track, id) == H2_PAL_OK);
  assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_ERR_BUSY);
  assert(h2_gizclaw_pcm_capture_discard(track, id) == H2_PAL_OK);
  assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_ERR_BUSY);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_ERR_BUSY);
  const uint8_t pcm[2] = {0x32, 0x71};
  assert(h2_gizclaw_pcm_capture_frame_submit(track, id, pcm, sizeof(pcm),
                                             H2_PAL_OK) == H2_PAL_OK);
  assert(capture_snapshot(track, id).state == H2_GIZCLAW_PCM_CAPTURE_DISCARDED);
  assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
}

static void test_owned_pcm_track_binding(void) {
  test_env_t env;
  h2_gizclaw_service_t* service = create_service(&env, 2u);
  h2_gizclaw_track_t* track = NULL;
  const h2_gizclaw_pcm_track_config_t config = {
      .allocator = service->client_config.allocator,
      .uplink_capacity = 1024u,
      .downlink_capacity = 1024u};
  assert(h2_gizclaw_pcm_track_create(&config, &track) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_ERR_BUSY);
  uint8_t pcm[640], output[640];
  memset(pcm, 0x17, sizeof(pcm));
  size_t len = 0u;
  assert(h2_gizclaw_pcm_track_write(track, pcm, sizeof(pcm)) == H2_PAL_OK);
  assert(h2_gizclaw_service_pcm_read_internal(service, output, sizeof(output),
                                              &len) == H2_PAL_OK);
  assert(len == sizeof(pcm) && memcmp(pcm, output, len) == 0);
  assert(h2_gizclaw_service_pcm_write_internal(service, pcm, sizeof(pcm)) ==
         H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_read(track, output, sizeof(output)) == H2_PAL_OK);
  assert(memcmp(pcm, output, sizeof(pcm)) == 0);
  assert(h2_gizclaw_service_unset_track(service, track) == H2_PAL_OK);
  assert(h2_gizclaw_service_set_track(service, track) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  assert(h2_gizclaw_pcm_track_destroy(&track) == H2_PAL_OK);
}

typedef struct time_test {
  h2_atomic_uint_t calls;
  h2_atomic_size_t offset;
  h2_atomic_size_t wall;
  h2_atomic_bool_t valid;
  h2_atomic_bool_t http_gate;
  const char* first_body;
  const char* expected_url;
  h2_pal_result_t first_result;
  h2_pal_result_t set_result;
} time_test_t;

static void time_test_init(time_test_t* test) {
  assert(h2_atomic_uint_init(&test->calls, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_size_init(&test->offset, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_size_init(&test->wall, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&test->valid, false) == H2_ATOMIC_OK);
  assert(h2_atomic_bool_init(&test->http_gate, false) == H2_ATOMIC_OK);
}

static h2_pal_result_t time_test_mono(void* user, uint64_t* out) {
  time_test_t* test = user;
  h2_pal_result_t rc =
      h2_pal_time_get_monotonic_ms(h2_desktop_platform_time_api(), out);
  *out += h2_atomic_load(&test->offset);
  return rc;
}
static h2_pal_result_t time_test_wall(void* user, uint64_t* out) {
  *out = h2_atomic_load(&((time_test_t*)user)->wall);
  return H2_PAL_OK;
}
static h2_pal_result_t time_test_status(void* user,
                                        h2_pal_time_wall_status_t* out) {
  out->valid = h2_atomic_load(&((time_test_t*)user)->valid);
  return H2_PAL_OK;
}
static h2_pal_result_t time_test_set(void* user, uint64_t value) {
  time_test_t* test = user;
  if (test->set_result != H2_PAL_OK) return test->set_result;
  h2_atomic_store(&test->wall, value);
  h2_atomic_store(&test->valid, true);
  return H2_PAL_OK;
}
static int time_test_http(void* user, const h2_pal_http_request_t* req,
                          h2_pal_http_response_t* response) {
  time_test_t* test = user;
  unsigned call = h2_atomic_fetch_add(&test->calls, 1);
  const char* expected = test->expected_url != NULL
                             ? test->expected_url
                             : "http://example.test:9821/server-info";
  assert(req->url.len == strlen(expected));
  assert(strcmp(req->url.data, expected) == 0);
  while (!h2_atomic_load(&test->http_gate)) {
    if (h2_pal_http_request_is_canceled(req)) return H2_PAL_ERR_CLOSED;
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  if (call == 0 && test->first_result != H2_PAL_OK) return test->first_result;
  const char* body =
      call == 0 && test->first_body != NULL
          ? test->first_body
          : "{\"server_time\" : 1735689600123, \"version\":\"test\"}";
  response->body = (uint8_t*)body;
  response->body_len = strlen(body);
  response->status_code = 200;
  return H2_PAL_OK;
}
static h2_gizclaw_time_sync_status_t time_test_wait(
    h2_gizclaw_service_t* service, h2_gizclaw_time_sync_state_t state) {
  for (unsigned i = 0; i < 3000; ++i) {
    h2_gizclaw_time_sync_status_t status;
    assert(h2_gizclaw_service_get_time_sync_status(service, &status) ==
           H2_PAL_OK);
    if (status.state == state) return status;
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  assert(!"time sync state timeout");
  return (h2_gizclaw_time_sync_status_t){0};
}
/* A Service has one connection lifetime. Reconnect creates a fresh Service
 * while retaining the platform clock; ordinary network polls do not resync. */
static void test_time_sync_reconnect(void) {
  time_test_t test = {0};
  time_test_init(&test);
  const h2_pal_time_vtable_t tv = {.get_monotonic_ms = time_test_mono,
                                   .get_wall_ms = time_test_wall,
                                   .get_wall_status = time_test_status,
                                   .set_wall_ms = time_test_set};
  const h2_pal_time_api_t time = {.user = &test, .vtable = &tv};
  const h2_pal_http_vtable_t hv = {.request = time_test_http};
  const h2_pal_http_api_t http = {.user = &test, .vtable = &hv};
  for (unsigned connection = 0; connection < 2; ++connection) {
    test_env_t env;
    h2_gizclaw_service_t* service = create_service(&env, 2);
    service->config.on_event = NULL;
    service->client_config.time = &time;
    service->client_config.http = &http;
    service->client_config.server_endpoint =
        (h2_gizclaw_str_t){"example.test:9821", 17};
    h2_atomic_store(&test.http_gate, false);
    h2_atomic_store(&env.connect_gate, false);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    /* Every connection calibrates before its offer, including a reconnect
     * whose clock is already set: that clock may have drifted. */
    wait_for_count(&test.calls, connection + 1);
    assert(time_test_wait(service, H2_GIZCLAW_TIME_SYNC_RUNNING).attempts == 1);
    assert(h2_atomic_load(&env.connect_count) == 0);
    uint64_t wall = 0;
    assert(h2_pal_time_get_wall_ms(&time, &wall) ==
           (connection == 0 ? H2_PAL_TIME_ERR_UNCALIBRATED : H2_PAL_OK));
    h2_atomic_store(&test.http_gate, true);
    assert(time_test_wait(service, H2_GIZCLAW_TIME_SYNC_SUCCEEDED).attempts ==
           1);
    h2_atomic_store(&env.connect_gate, true);
    wait_for_count(&env.connect_count, 1);
    /* Even beyond the task-start retry deadline, successful calibration must
     * remain once per connection, rather than once per network poll. */
    h2_atomic_fetch_add(&test.offset, 60001);
    unsigned polls = h2_atomic_load(&env.poll_count);
    wait_for_count(&env.poll_count, polls + 100);
    assert(h2_atomic_load(&test.calls) == connection + 1);
    h2_atomic_store(&env.disconnect, true);
    wait_until(&env, 0, 1, 0);
    assert(env.terminal_result == H2_PAL_ERR_CLOSED);
    assert(h2_gizclaw_service_start(service) == H2_PAL_ERR_INVALID_STATE);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_start(service) == H2_PAL_ERR_INVALID_STATE);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    assert(h2_pal_time_get_wall_ms(&time, &wall) == H2_PAL_OK);
    assert(wall == 1735689600123ull);
  }
  assert(h2_atomic_load(&test.calls) == 2);
}

static void test_time_sync_endpoint_urls(void) {
  const struct {
    const char* endpoint;
    size_t length;
    const char* url;
  } cases[] = {
      {"example.test:9821", 0, "http://example.test:9821/server-info"},
      {"example.test:9821///", 0, "http://example.test:9821/server-info"},
      {"http://example.test:9821/", 0, "http://example.test:9821/server-info"},
      {"https://example.test:9821", 0, "https://example.test:9821/server-info"},
      {"https://example.test:9821/api///", 0,
       "https://example.test:9821/api/server-info"},
      {"https://example.test:9821/api///ignored",
       sizeof("https://example.test:9821/api///") - 1u,
       "https://example.test:9821/api/server-info"},
      {"https://", 0, NULL},
      {"http://", 0, NULL},
      {"/", 0, NULL},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    time_test_t test = {.expected_url = cases[i].url};
    time_test_init(&test);
    h2_atomic_store(&test.http_gate, true);
    const h2_pal_time_vtable_t tv = {.get_monotonic_ms = time_test_mono,
                                     .get_wall_ms = time_test_wall,
                                     .get_wall_status = time_test_status,
                                     .set_wall_ms = time_test_set};
    const h2_pal_time_api_t time = {.user = &test, .vtable = &tv};
    const h2_pal_http_vtable_t hv = {.request = time_test_http};
    const h2_pal_http_api_t http = {.user = &test, .vtable = &hv};
    test_env_t env;
    h2_gizclaw_service_t* service = create_service(&env, 2);
    service->config.on_event = NULL;
    service->client_config.time = &time;
    service->client_config.http = &http;
    service->client_config.server_endpoint = (h2_gizclaw_str_t){
        cases[i].endpoint,
        cases[i].length ? cases[i].length : strlen(cases[i].endpoint)};
    h2_atomic_store(&env.connect_gate, false);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    h2_gizclaw_time_sync_status_t status =
        time_test_wait(service, cases[i].url ? H2_GIZCLAW_TIME_SYNC_SUCCEEDED
                                             : H2_GIZCLAW_TIME_SYNC_RETRY);
    assert(status.attempts == 1);
    assert(status.last_result ==
           (cases[i].url ? H2_PAL_OK : H2_PAL_ERR_INVALID_ARG));
    assert(h2_atomic_load(&test.calls) == (cases[i].url ? 1u : 0u));
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

static void test_preconnect_time_stop(void) {
  for (unsigned waiting_retry = 0; waiting_retry < 2; ++waiting_retry) {
    test_env_t env;
    time_test_t test = {.first_result = H2_PAL_ERR_IO};
    time_test_init(&test);
    const h2_pal_time_vtable_t tv = {.get_monotonic_ms = time_test_mono,
                                     .get_wall_ms = time_test_wall,
                                     .get_wall_status = time_test_status,
                                     .set_wall_ms = time_test_set};
    const h2_pal_time_api_t time = {.user = &test, .vtable = &tv};
    const h2_pal_http_vtable_t hv = {.request = time_test_http};
    const h2_pal_http_api_t http = {.user = &test, .vtable = &hv};
    h2_gizclaw_service_t* service = create_service(&env, 2);
    service->config.on_event = NULL;
    service->client_config.time = &time;
    service->client_config.http = &http;
    service->client_config.server_endpoint =
        (h2_gizclaw_str_t){"example.test:9821", 17};
    h2_atomic_store(&test.http_gate, waiting_retry != 0);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    wait_for_count(&test.calls, 1);
    if (waiting_retry) time_test_wait(service, H2_GIZCLAW_TIME_SYNC_RETRY);
    assert(h2_atomic_load(&env.connect_count) == 0);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_atomic_load(&env.connect_count) == 0);
    assert(!h2_atomic_load(&test.valid));
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

/* A platform-owned clock cannot be set; one attempt ends calibration. */
static void test_unsettable_time_sync(void) {
  test_env_t env;
  time_test_t test = {.set_result = H2_PAL_ERR_UNSUPPORTED};
  time_test_init(&test);
  h2_atomic_store(&test.wall, 1700000000000ull);
  h2_atomic_store(&test.valid, true);
  h2_atomic_store(&test.http_gate, true);
  const h2_pal_time_vtable_t tv = {.get_monotonic_ms = time_test_mono,
                                   .get_wall_ms = time_test_wall,
                                   .get_wall_status = time_test_status,
                                   .set_wall_ms = time_test_set};
  const h2_pal_time_api_t time = {.user = &test, .vtable = &tv};
  const h2_pal_http_vtable_t hv = {.request = time_test_http};
  const h2_pal_http_api_t http = {.user = &test, .vtable = &hv};
  h2_gizclaw_service_t* service = create_service(&env, 2);
  service->config.on_event = NULL;
  service->client_config.time = &time;
  service->client_config.http = &http;
  service->client_config.server_endpoint =
      (h2_gizclaw_str_t){"example.test:9821", 17};
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_time_sync_status_t status =
      time_test_wait(service, H2_GIZCLAW_TIME_SYNC_RETRY);
  assert(status.attempts == 1 && status.last_result == H2_PAL_ERR_UNSUPPORTED);
  /* Advance past many retry periods; no further attempt is made. */
  for (unsigned n = 0; n < 50; ++n) {
    h2_atomic_fetch_add(&test.offset, 30001);
    h2_pal_mutex_lock(service->config.sync, service->mutex);
    h2_pal_cond_broadcast(service->config.sync, service->progress_cond);
    h2_pal_mutex_unlock(service->config.sync, service->mutex);
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  assert(h2_atomic_load(&test.calls) == 1);
  assert(h2_gizclaw_service_get_time_sync_status(service, &status) ==
         H2_PAL_OK);
  assert(status.attempts == 1 && status.state == H2_GIZCLAW_TIME_SYNC_RETRY);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

/* Without an HTTP API calibration is UNSUPPORTED and final: a valid clock
 * connects and no retry interval restarts it; an unset clock cannot connect. */
static void test_no_http_time_sync(void) {
  for (unsigned valid = 0; valid < 2; ++valid) {
    test_env_t env;
    time_test_t test = {0};
    time_test_init(&test);
    const h2_pal_time_vtable_t tv = {.get_monotonic_ms = time_test_mono,
                                     .get_wall_ms = time_test_wall,
                                     .get_wall_status = time_test_status,
                                     .set_wall_ms = time_test_set};
    const h2_pal_time_api_t time = {.user = &test, .vtable = &tv};
    h2_gizclaw_service_t* service = create_service(&env, 2);
    service->config.on_event = NULL;
    service->client_config.time = &time;
    service->client_config.http = NULL;
    service->client_config.server_endpoint =
        (h2_gizclaw_str_t){"example.test:9821", 17};
    if (valid) {
      h2_atomic_store(&test.wall, 1700000000000ull);
      h2_atomic_store(&test.valid, true);
    }
    h2_atomic_store(&env.connect_gate, true);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    h2_gizclaw_time_sync_status_t status;
    if (valid) {
      wait_for_count(&env.connect_count, 1);
      /* Advance past many retry periods while the network task keeps polling.
       */
      for (unsigned n = 0; n < 50; ++n) {
        h2_atomic_fetch_add(&test.offset, 30001);
        unsigned polls = h2_atomic_load(&env.poll_count);
        wait_for_count(&env.poll_count, polls + 2);
      }
      assert(service->time_task == NULL);
      assert(h2_gizclaw_service_get_time_sync_status(service, &status) ==
             H2_PAL_OK);
      assert(status.attempts == 0 &&
             status.state == H2_GIZCLAW_TIME_SYNC_RETRY &&
             status.last_result == H2_PAL_ERR_UNSUPPORTED);
    } else {
      wait_until(&env, 0, 1, 0);
      assert(env.terminal_result == H2_PAL_TIME_ERR_UNCALIBRATED);
      assert(h2_atomic_load(&env.connect_count) == 0);
      assert(h2_gizclaw_service_get_time_sync_status(service, &status) ==
             H2_PAL_OK);
      assert(status.attempts == 1 &&
             status.state == H2_GIZCLAW_TIME_SYNC_RETRY &&
             status.last_result == H2_PAL_ERR_UNSUPPORTED);
    }
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
  }
}

/* A transport that drops the server-info connection (CLOSED) while the
 * Service keeps running is an ordinary failure: cold boot retries it. */
static void test_closed_http_retries_cold_boot(void) {
  test_env_t env;
  time_test_t test = {.first_result = H2_PAL_ERR_CLOSED};
  time_test_init(&test);
  h2_atomic_store(&test.http_gate, true);
  const h2_pal_time_vtable_t tv = {.get_monotonic_ms = time_test_mono,
                                   .get_wall_ms = time_test_wall,
                                   .get_wall_status = time_test_status,
                                   .set_wall_ms = time_test_set};
  const h2_pal_time_api_t time = {.user = &test, .vtable = &tv};
  const h2_pal_http_vtable_t hv = {.request = time_test_http};
  const h2_pal_http_api_t http = {.user = &test, .vtable = &hv};
  h2_gizclaw_service_t* service = create_service(&env, 2);
  service->config.on_event = NULL;
  service->client_config.time = &time;
  service->client_config.http = &http;
  service->client_config.server_endpoint =
      (h2_gizclaw_str_t){"example.test:9821", 17};
  h2_atomic_store(&env.connect_gate, true);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  h2_gizclaw_time_sync_status_t status =
      time_test_wait(service, H2_GIZCLAW_TIME_SYNC_RETRY);
  assert(status.attempts == 1 && status.last_result == H2_PAL_ERR_CLOSED);
  assert(h2_atomic_load(&env.connect_count) == 0);
  for (unsigned n = 0; n < 3000 && h2_atomic_load(&test.calls) < 2; ++n) {
    h2_atomic_fetch_add(&test.offset, 30001);
    h2_pal_mutex_lock(service->config.sync, service->mutex);
    h2_pal_cond_broadcast(service->config.sync, service->progress_cond);
    h2_pal_mutex_unlock(service->config.sync, service->mutex);
    h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
  }
  status = time_test_wait(service, H2_GIZCLAW_TIME_SYNC_SUCCEEDED);
  assert(status.attempts == 2 && status.last_result == H2_PAL_OK);
  wait_for_count(&env.connect_count, 1);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

/* A clock that is set but stale (an RTC that drifted through deep sleep) is
 * calibrated against server-info before the offer is sent. */
static void test_stale_clock_calibrates_before_connect(void) {
  test_env_t env;
  time_test_t test = {0};
  time_test_init(&test);
  const h2_pal_time_vtable_t tv = {.get_monotonic_ms = time_test_mono,
                                   .get_wall_ms = time_test_wall,
                                   .get_wall_status = time_test_status,
                                   .set_wall_ms = time_test_set};
  const h2_pal_time_api_t time = {.user = &test, .vtable = &tv};
  const h2_pal_http_vtable_t hv = {.request = time_test_http};
  const h2_pal_http_api_t http = {.user = &test, .vtable = &hv};
  h2_gizclaw_service_t* service = create_service(&env, 2);
  service->config.on_event = NULL;
  service->client_config.time = &time;
  service->client_config.http = &http;
  service->client_config.server_endpoint =
      (h2_gizclaw_str_t){"example.test:9821", 17};
  h2_atomic_store(&test.wall, 1700000000000ull);
  h2_atomic_store(&test.valid, true);
  h2_atomic_store(&env.connect_gate, false);
  assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
  wait_for_count(&test.calls, 1);
  assert(h2_atomic_load(&env.connect_count) == 0);
  h2_atomic_store(&test.http_gate, true);
  wait_for_count(&env.connect_count, 1);
  uint64_t value = 0u;
  assert(h2_pal_time_get_wall_ms(&time, &value) == H2_PAL_OK);
  assert(value == 1735689600123ull);
  h2_gizclaw_time_sync_status_t status;
  assert(h2_gizclaw_service_get_time_sync_status(service, &status) ==
         H2_PAL_OK);
  assert(status.state == H2_GIZCLAW_TIME_SYNC_SUCCEEDED &&
         status.attempts == 1);
  h2_atomic_store(&env.connect_gate, true);
  assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
}

static void test_automatic_time_sync(void) {
  const char* invalid[] = {NULL,
                           "{\"server_time\":0}",
                           "{\"server_time\":-1}",
                           "{\"server_time\":1.5}",
                           "{\"server_time\":\"1735689600123\"}",
                           "{\"nested\":{\"server_time\":1735689600123}}",
                           "{\"server_time\":18446744073709551616}",
                           "{\"server_time\":9007199254740992}",
                           "{\"server_time\":1e3}",
                           "{\"server_time\":1735689600123}garbage"};
  for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
    test_env_t env;
    time_test_t test = {.first_body = invalid[i],
                        .first_result = i == 0 ? H2_PAL_ERR_IO : H2_PAL_OK};
    time_test_init(&test);
    const h2_pal_time_vtable_t tv = {.get_monotonic_ms = time_test_mono,
                                     .get_wall_ms = time_test_wall,
                                     .get_wall_status = time_test_status,
                                     .set_wall_ms = time_test_set};
    const h2_pal_time_api_t time = {.user = &test, .vtable = &tv};
    const h2_pal_http_vtable_t hv = {.request = time_test_http};
    const h2_pal_http_api_t http = {.user = &test, .vtable = &hv};
    h2_gizclaw_service_t* service = create_service(&env, 2);
    service->config.on_event = NULL;
    service->client_config.time = &time;
    service->client_config.http = &http;
    service->client_config.server_endpoint =
        (h2_gizclaw_str_t){"example.test:9821", 17};
    uint64_t value = 999;
    assert(h2_pal_time_get_wall_ms(&time, &value) ==
           H2_PAL_TIME_ERR_UNCALIBRATED);
    assert(value == 0);
    assert(h2_pal_time_get_monotonic_ms(&time, &value) == H2_PAL_OK);
    if (i == 0) {
      h2_atomic_store(&test.wall, 1700000000000ull);
      h2_atomic_store(&test.valid, true);
    }
    h2_atomic_store(&env.connect_gate, false);
    assert(h2_gizclaw_service_start(service) == H2_PAL_OK);
    wait_for_count(&test.calls, 1);
    if (i == 0) {
      /* A retained valid clock is refreshed once before the offer; a failed
       * refresh keeps that clock and the connection proceeds. */
      assert(h2_atomic_load(&env.connect_count) == 0);
      h2_atomic_store(&test.http_gate, true);
      wait_for_count(&env.connect_count, 1);
      h2_atomic_store(&env.connect_gate, true);
    }
    if (i == 0) {
      unsigned polls = h2_atomic_load(&env.poll_count);
      wait_for_count(&env.poll_count, polls + 2);
    } else {
      assert(h2_atomic_load(&env.connect_count) == 0);
    }
    h2_atomic_store(&test.http_gate, true);
    h2_gizclaw_time_sync_status_t status =
        time_test_wait(service, H2_GIZCLAW_TIME_SYNC_RETRY);
    assert(status.last_result != H2_PAL_OK && status.attempts == 1);
    assert(h2_atomic_load(&test.valid) == (i == 0));
    if (i == 0) {
      assert(h2_pal_time_get_wall_ms(&time, &value) == H2_PAL_OK);
      assert(value == 1700000000000ull);
    }
    /* Advance only monotonic time and wake the retry timer. */
    for (unsigned n = 0; n < 3000 && h2_atomic_load(&test.calls) < 2; ++n) {
      h2_atomic_fetch_add(&test.offset, 30001);
      h2_pal_mutex_lock(service->config.sync, service->mutex);
      h2_pal_cond_broadcast(service->config.sync, service->progress_cond);
      h2_pal_mutex_unlock(service->config.sync, service->mutex);
      h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1);
    }
    status = time_test_wait(service, H2_GIZCLAW_TIME_SYNC_SUCCEEDED);
    assert(status.attempts == 2 && status.last_result == H2_PAL_OK);
    h2_atomic_store(&env.connect_gate, true);
    wait_for_count(&env.connect_count, 1);
    assert(h2_pal_time_get_wall_ms(&time, &value) == H2_PAL_OK);
    assert(value == 1735689600123ull);
    assert(h2_gizclaw_service_stop(service) == H2_PAL_OK);
    assert(h2_gizclaw_service_deinit(service) == H2_PAL_OK);
    /* Connection loss and retained sleep do not invalidate a running clock. */
    assert(h2_pal_time_get_wall_ms(&time, &value) == H2_PAL_OK);
    test.set_result = H2_PAL_ERR_IO;
    assert(h2_pal_time_set_wall_ms(&time, 1) == H2_PAL_ERR_IO);
    assert(h2_pal_time_get_wall_ms(&time, &value) == H2_PAL_OK);
    assert(value == 1735689600123ull);
    /* Reset/clock loss starts a new validity lifetime. */
    h2_atomic_store(&test.valid, false);
    assert(h2_pal_time_get_wall_ms(&time, &value) ==
           H2_PAL_TIME_ERR_UNCALIBRATED);
    assert(value == 0);
  }
}

int main(int argc, char** argv) {
  assert(h2_atomic_uint_init(&s_queue_send_timeout_ms, 0u) == H2_ATOMIC_OK);
  assert(h2_atomic_uint_init(&s_runtime_notify_count, 0u) == H2_ATOMIC_OK);
#ifdef H2_GIZCLAW_PLAYER_LIVE
  if (argc >= 2 && strcmp(argv[1], "--player-live") == 0)
    return player_live(argc, argv);
#endif
  if (argc == 2 && strcmp(argv[1], "--app-hooks-only") == 0) {
    test_stream_data_task_handoff();
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "--download-stream-only") == 0) {
    test_stream_sink_one_shot();
    test_audio_play_request();
    test_track_unset_waits_for_read_and_write();
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "--group-download-only") == 0) {
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "--managed-capture-only") == 0) {
    test_capture_begin_during_detach();
    test_frozen_capture_keeps_service_binding();
    test_pcm_activity_survives_track_replacement();
    test_speech_adopt_preserves_service_lock_error();
    test_session_rejects_admitted_speech_input();
    test_conversation_completion_retries_owner_lock();
    test_conversation_adopts_local_capture();
    test_speech_adopts_capture_across_rounds();
    test_speech_detach_releases_legacy_window();
    test_speech_retirement_retries_audio_lock();
    test_speech_retirement_retries_inner_locks();
    test_speech_admission_after_stop();
    test_capture_producer_lease_blocks_track_unset();
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "--pcm-stream-only") == 0) {
    test_speech_adopts_capture_across_rounds();
    test_speech_detach_releases_legacy_window();
    test_speech_retirement_retries_audio_lock();
    test_speech_retirement_retries_inner_locks();
    test_speech_admission_after_stop();
    test_capture_producer_lease_blocks_track_unset();
    test_asr_from_owned_pcm_track();
    test_speech_options_and_created_lifetime();
    test_speech_managed_requests();
    test_owned_pcm_track_binding();
    test_service_uplink_start_failure_cleans_network_task();
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "--stream-data-only") == 0) {
    test_speedtest_managed_requests();
    test_stream_data_task_handoff();
    test_stream_data_task_parallel_requests();
    test_rejected_stream_submission_releases_lane();
    test_service_partial_start_and_join_failures();
    h2_gizclaw_service_test_set_client_ops(NULL);
    puts("gizclaw stream lane task tests passed");
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "--speedtest-only") == 0) {
    test_speedtest_managed_requests();
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "--player-handoff-only") == 0) {
    test_device_player_reuses_download_handoffs();
    puts("gizclaw player handoff lifecycle tests passed");
    return 0;
  }
  assert(argc == 1);
  test_preconnect_time_stop();
  test_stale_clock_calibrates_before_connect();
  test_automatic_time_sync();
  test_unsettable_time_sync();
  test_no_http_time_sync();
  test_closed_http_retries_cold_boot();
  test_time_sync_reconnect();
  test_time_sync_endpoint_urls();
  test_stream_sink_one_shot();
  test_run_stop_downlink();
  test_workspace_reload_with_options();
  test_workspace_selection_boundaries();
  test_req_remote_error_mapping();
  test_workspace_pending_error_mapping();
  test_capture_begin_during_detach();
  test_frozen_capture_keeps_service_binding();
  test_pcm_activity_survives_track_replacement();
  test_speech_adopt_preserves_service_lock_error();
  test_session_rejects_admitted_speech_input();
  test_conversation_completion_retries_owner_lock();
  test_conversation_adopts_local_capture();
  test_speech_adopts_capture_across_rounds();
  test_speech_detach_releases_legacy_window();
  test_speech_retirement_retries_audio_lock();
  test_speech_retirement_retries_inner_locks();
  test_speech_admission_after_stop();
  test_capture_producer_lease_blocks_track_unset();
  test_asr_from_owned_pcm_track();
  test_owned_pcm_track_binding();
  test_debug_set_request_paths();
  test_debug_get_request_paths();
  test_debug_state_paths();
  test_debug_start_stop_race();
  test_firmware_public_request_paths();
  test_service_partial_start_and_join_failures();
  test_service_terminal_callback_obeys_poll_budget();
  test_conversation_accepts_downstream_events();
  test_conversation_downlink_counters();
  test_conversation_downlink_policy();
  test_conversation_downlink_waits_for_bos();
  test_conversation_downlink_release_keeps_closed();
  test_conversation_drains_events_between_turns();
  test_diagnostics_public_invalid_arguments();
  test_speedtest_managed_requests();
  test_stream_data_task_handoff();
  test_stream_data_task_parallel_requests();
  test_rejected_stream_submission_releases_lane();
  test_service_event_queue_backpressure();
  test_conversation_public_audio_tasks();
  test_conversation_send_text();
  test_audio_play_request();
  test_speech_options_and_created_lifetime();
  test_service_uplink_start_failure_cleans_network_task();
  test_speech_managed_requests();
  test_track_read_validation_and_rebinding();
  test_track_unset_waits_for_read_and_write();
  test_social_full_page_arena_growth();
  test_group_member_request_paths();
  test_friend_group_public_request_paths();
  test_friend_public_request_paths();
  test_social_ping_request_paths();
  test_public_profile_request_paths();
  test_req_start_backpressure_deadline_and_cancel();
  test_contact_and_group_public_paths();
  test_contact_mutation_requests();
  test_unavailable_workspace_without_a_workflow_alias();
  test_workspace_request_and_response_paths();
  test_workspace_list_options();
  test_workspace_direct_input_update();
  test_workspace_safety_fence();
  test_workspace_fence_server_readback();
  test_workspace_fence_session_flow();
  test_req_wait_does_not_require_callback_dispatch();
  test_req_callback_reference_and_independent_wait();
  test_req_dispatch_queue_full_drops_hook_and_settles();
  test_req_profile_no_poll_and_copied_results();
  test_req_profile_put_copies_input_and_checks_parser();
  test_req_cancel_stop_and_created_lifetime();
  test_req_response_errors();
  test_req_multiple_waiters_and_queued_close();
  test_req_register_and_peer_delete();
  test_req_ping_execution_timing();
  test_req_unary_context_lifetime();
  test_device_provider_pal_and_player();
  test_remote_wifi_runtime_persistence();
  test_device_modem_and_battery_hwd();
  test_device_playback_speaker_hooks();
  test_device_player_timed_start();
  test_device_seek_reuses_download_storage();
  test_device_seek_download_failures_and_stop();
  test_device_player_reuses_download_handoffs();
  test_device_player_formats();
  test_device_player_rate();
  test_device_forwards_find_and_social_ping();
  test_device_configuration_rpcs();
  test_device_provider_methods_validation();
  test_audio_free_social_methods_owner_initializes();
  test_device_identifiers_imeis();
  test_device_audioplayer_error_telemetry();
  test_device_ota_telemetry_copy();
  test_ota_status_before_stage_failure();
  test_ota_status_successful_stage();
  test_req_telemetry_copy_and_backpressure();
  test_req_telemetry_network_identity();
  test_req_telemetry_activity();
  test_req_telemetry_kv();
  test_deinit_refusal_names_holders_once();
  test_req_workflow_public_paths();
  test_workflow_tag_selectors();
  h2_gizclaw_async_rpc_test_set_ops(NULL);
  test_fifo_capacity_and_dispatch();
  test_runtime_dispatch_notifies_runtime();
  test_pending_operation_does_not_block_following_work();
  test_queued_cancel_and_stop_drain();
  test_stop_cancels_running_without_inline_callback();
  test_connect_failure_is_terminal();
  test_stop_during_connect_settles_queued_request();
  test_req_do_after_stop_before_start();
  test_event_dispatch_failure_is_terminal();
  test_operation_error_and_transport_closed();
  test_running_cancel_is_idempotent_and_late_safe();
  test_callback_can_submit_cancel_and_release();
  test_prepare_init_and_poll_failures_are_terminal();
  test_original_cancel_and_unstarted_lifecycle();
  test_task_start_failure_can_deinit();
  h2_gizclaw_service_test_set_client_ops(NULL);
  puts("h2_gizclaw service tests passed");
  return 0;
}
