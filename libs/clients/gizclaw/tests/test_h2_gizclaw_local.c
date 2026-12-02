#include "h2_desktop_platform.h"
#include "h2_gizclaw_local.h"
#include "h2_gizclaw_service.h"
#include "payload/system.pb.h"
#include "payload/tool.pb.h"
#include "pb_decode.h"
#include "pb_encode.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static _Atomic int live_allocations;
static void* allocate(void* u, size_t n) {
  (void)u;
  void* p = malloc(n);
  if (p) {
    memset(p, 0xa5, n);
    ++live_allocations;
  }
  return p;
}
static void* resize(void* u, void* p, size_t n) {
  (void)u;
  void* v = realloc(p, n);
  if (!p && v) ++live_allocations;
  return v;
}
static void release(void* u, void* p) {
  (void)u;
  if (p) {
    --live_allocations;
    free(p);
  }
}
static const h2_pal_mem_vtable_t memory_vtable = {allocate, resize, release,
                                                  NULL};
static const h2_pal_mem_api_t memory = {.vtable = &memory_vtable};
static const h2_pal_task_api_t* base_task;
static h2_pal_task_t* rpc_task;
static int fail_join;
static unsigned device_starts;
static int task_start(void* u, const h2_pal_task_options_t* o,
                      h2_pal_task_entry_t e, void* c, h2_pal_task_t** out) {
  (void)u;
  int rc = h2_pal_task_start(base_task, o, e, c, out);
  if (!rc && !strcmp(o->name, "$gizclaw/device")) ++device_starts;
  if (!rc && !strcmp(o->name, "$gizclaw/local")) rpc_task = *out;
  return rc;
}
static int task_join(void* u, h2_pal_task_t* t) {
  (void)u;
  if (t == rpc_task && fail_join) {
    fail_join = 0;
    return H2_PAL_ERR_IO;
  }
  return h2_pal_task_join(base_task, t);
}
static const h2_pal_task_vtable_t task_vtable = {task_start, task_join};
static const h2_pal_task_api_t tasks = {.vtable = &task_vtable};
typedef struct fixture {
  uint32_t volume;
  bool muted;
  _Atomic int reads, writes, completions, completion_result, entered, gate,
      error, deferred, deferred_closes, deferred_close_result;
  pthread_t invoke_thread, completion_thread;
} fixture_t;
static int speaker_read(void* u, h2_gizclaw_mhs_read_t* out) {
  fixture_t* f = u;
  ++f->reads;
  out->speaker =
      (gizclaw_rpc_v1_SpeakerHwdReadResponse){.has_volume_percent = true,
                                              .volume_percent = f->volume,
                                              .has_muted = true,
                                              .muted = f->muted};
  return H2_PAL_OK;
}
static int speaker_write(void* u, const h2_gizclaw_mhs_write_t* in,
                         h2_gizclaw_mhs_read_t* out) {
  fixture_t* f = u;
  ++f->writes;
  if (in->speaker.has_volume_percent) f->volume = in->speaker.volume_percent;
  if (in->speaker.has_muted) f->muted = in->speaker.muted;
  return speaker_read(u, out);
}
static int wifi_read(void* u, h2_gizclaw_mhs_read_t* out) {
  (void)u;
  out->wifi = (gizclaw_rpc_v1_WifiHwdReadResponse){.has_connected = true,
                                                   .connected = false};
  return H2_PAL_OK;
}
static int display_read(void* u, h2_gizclaw_mhs_read_t* out) {
  (void)u;
  out->display.has_brightness_percent = true;
  out->display.brightness_percent = 40u;
  return H2_PAL_OK;
}
static void completed(void* u, int rc) {
  fixture_t* f = u;
  f->completion_thread = pthread_self();
  atomic_store(&f->completion_result, rc);
  ++f->completions;
}
static int deferred_poll(void* user, h2_gizclaw_rpc_provider_response_t* out) {
  fixture_t* f = user;
  if (atomic_load(&f->gate)) return H2_PAL_ERR_WOULD_BLOCK;
  out->on_complete = completed;
  out->complete_user = f;
  return H2_PAL_OK;
}
static void deferred_close(void* user, int result) {
  fixture_t* f = user;
  atomic_store(&f->deferred_close_result, result);
  ++f->deferred_closes;
}
static int product_find(void* u, h2_gizclaw_tool_t tool,
                        h2_gizclaw_rpc_bytes_t in,
                        h2_gizclaw_rpc_provider_response_t* out) {
  (void)in;
  assert(tool == H2_GIZCLAW_TOOL_DEVICE_FIND);
  fixture_t* f = u;
  f->invoke_thread = pthread_self();
  atomic_store(&f->entered, 1);
  if (atomic_load(&f->deferred)) {
    out->deferred = (h2_gizclaw_rpc_deferred_response_t){
        .user = f,
        .poll = deferred_poll,
        .close = deferred_close,
        .timeout_ms = (uint32_t)atomic_load(&f->deferred)};
    return H2_PAL_OK;
  }
  while (atomic_load(&f->gate))
    assert(h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u) ==
           H2_PAL_OK);
  if (atomic_load(&f->error)) return -1234;
  out->on_complete = completed;
  out->complete_user = f;
  return H2_PAL_OK;
}
typedef struct bytes {
  const uint8_t* data;
  size_t size;
} bytes_t;
static bool put_bytes(pb_ostream_t* s, const pb_field_t* f, void* const* u) {
  const bytes_t* b = *u;
  return pb_encode_tag_for_field(s, f) && pb_encode_string(s, b->data, b->size);
}
static bool get_bytes(pb_istream_t* s, const pb_field_t* f, void** u) {
  (void)f;
  bytes_t* b = *u;
  b->data = s->state;
  b->size = s->bytes_left;
  return pb_read(s, NULL, s->bytes_left);
}
static size_t encode(uint8_t* out, size_t capacity, const pb_msgdesc_t* desc,
                     const void* value) {
  pb_ostream_t stream = pb_ostream_from_buffer(out, capacity);
  assert(pb_encode(&stream, desc, value));
  return stream.bytes_written;
}
static h2_gizclaw_local_call_t* submit(h2_gizclaw_service_t* d, int method,
                                       const uint8_t* p, size_t n) {
  h2_gizclaw_local_call_t* c = NULL;
  assert(h2_gizclaw_local_submit(d, method, (h2_gizclaw_rpc_bytes_t){p, n},
                                 5000u, &c) == H2_PAL_OK);
  return c;
}
static h2_gizclaw_local_result_t wait_call(h2_gizclaw_local_call_t* c) {
  h2_gizclaw_local_result_t view;
  assert(h2_gizclaw_local_call_wait(c, 5000u, &view) == H2_PAL_OK);
  return view;
}
static void done(h2_gizclaw_local_call_t** c) {
  assert(h2_gizclaw_local_call_complete(*c, H2_PAL_OK) == H2_PAL_OK);
  assert(h2_gizclaw_local_call_release(c) == H2_PAL_OK && *c == NULL);
}
typedef struct discovered_mhs {
  bool speaker;
  bool display;
} discovered_mhs_t;

static bool decode_mhs_capability(pb_istream_t* stream, const pb_field_t* field,
                                  void** user) {
  (void)field;
  discovered_mhs_t* found = *user;
  bytes_t id = {0};
  bytes_t write_field = {0};
  gizclaw_rpc_v1_MhsV0InstanceCapability capability = {
      .id = {.funcs.decode = get_bytes, .arg = &id},
      .write_fields = {.funcs.decode = get_bytes, .arg = &write_field}};
  if (!pb_decode(stream, gizclaw_rpc_v1_MhsV0InstanceCapability_fields,
                 &capability))
    return false;
  if (capability.hwd == gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_SPEAKER) {
    assert(!found->speaker);
    assert(id.size == sizeof("speaker.fixture") - 1u);
    assert(memcmp(id.data, "speaker.fixture", id.size) == 0);
    assert(write_field.size == sizeof("volume_percent") - 1u);
    assert(memcmp(write_field.data, "volume_percent", write_field.size) == 0);
    found->speaker = true;
    return true;
  }
  assert(capability.hwd == gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_DISPLAY);
  assert(!found->display);
  assert(id.size == sizeof("display.fixture") - 1u);
  assert(memcmp(id.data, "display.fixture", id.size) == 0);
  assert(write_field.size == 0u);
  found->display = true;
  return true;
}

static void check_mhs_discovery(h2_gizclaw_service_t* service) {
  h2_gizclaw_local_call_t* call =
      submit(service, H2_GIZCLAW_RPC_CLIENT_RPC_METHODS_LIST, NULL, 0);
  h2_gizclaw_local_result_t view = wait_call(call);
  assert(view.result == H2_PAL_OK && !view.has_error);
  discovered_mhs_t found = {0};
  gizclaw_rpc_v1_ClientRpcMethodsListResponse methods = {
      .mhs_v0 = {.funcs.decode = decode_mhs_capability, .arg = &found}};
  pb_istream_t stream =
      pb_istream_from_buffer(view.payload.data, view.payload.len);
  assert(pb_decode(&stream, gizclaw_rpc_v1_ClientRpcMethodsListResponse_fields,
                   &methods));
  assert(found.speaker && found.display);
  done(&call);
}

static void wait_counter(_Atomic int* value, int target) {
  for (unsigned i = 0; i < 5000 && atomic_load(value) < target; ++i)
    assert(h2_pal_time_sleep_ms(h2_desktop_platform_time_api(), 1u) ==
           H2_PAL_OK);
  assert(atomic_load(value) == target);
}
int main(void) {
  base_task = h2_desktop_platform_task_api();
  fixture_t f = {.volume = 77u, .muted = true};
  const h2_gizclaw_tool_handler_t tool = {H2_GIZCLAW_TOOL_DEVICE_FIND,
                                          product_find, &f};
  static const char* const speaker_fields[] = {"volume_percent"};
  const h2_gizclaw_mhs_device_t devices[] = {
      {.id = "speaker.fixture",
       .hwd = gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_SPEAKER,
       .read = speaker_read,
       .write = speaker_write,
       .user = &f,
       .write_fields = speaker_fields,
       .write_field_count = 1u},
      {.id = "display.fixture",
       .hwd = gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_DISPLAY,
       .read = display_read},
      {.id = "wifi.fixture",
       .hwd = gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_WIFI,
       .read = wifi_read}};
  const h2_gizclaw_config_t config = {
      .allocator = &memory,
      .time = h2_desktop_platform_time_api(),
      .model = "local-fixture",
      .tool_handlers = &tool,
      .tool_handler_count = 1,
      .mhs_devices = devices,
      .mhs_device_count = sizeof(devices) / sizeof(devices[0])};
  const h2_gizclaw_service_config_t setup = {
      .client_config = &config,
      .task = &tasks,
      .sync = h2_desktop_platform_sync_api(),
      .queue = h2_desktop_platform_queue_api(),
      .operation_capacity = 4,
      .client_poll_timeout_ms = 1};
  h2_gizclaw_service_t* d = NULL;
  assert(h2_gizclaw_service_init(&setup, &d) == H2_PAL_OK && d);
  assert(h2_gizclaw_local_start(d) == H2_PAL_OK);
  check_mhs_discovery(d);
  assert(h2_gizclaw_local_retain(d) == H2_PAL_OK);
  h2_gizclaw_service_t* borrow = d;
  assert(h2_gizclaw_local_release(&borrow) == H2_PAL_OK && !borrow);
  h2_gizclaw_local_call_t* c =
      submit(d, H2_GIZCLAW_RPC_CLIENT_TOOL_V0_LIST, NULL, 0);
  h2_gizclaw_local_result_t view = wait_call(c);
  assert(view.result == H2_PAL_OK && !view.has_error);
  gizclaw_rpc_v1_ClientToolV0ListResponse list = {0};
  pb_istream_t input =
      pb_istream_from_buffer(view.payload.data, view.payload.len);
  assert(pb_decode(&input, gizclaw_rpc_v1_ClientToolV0ListResponse_fields,
                   &list) &&
         list.tools_count == 4);
  bool found = false;
  for (size_t i = 0; i < list.tools_count; ++i)
    if (list.tools[i] == gizclaw_rpc_v1_ClientTool_CLIENT_TOOL_DEVICE_FIND)
      found = true;
  assert(found);
  done(&c);
  uint8_t inner[64], request[512];
  gizclaw_rpc_v1_SpeakerHwdWriteRequest write = {.has_volume_percent = true,
                                                 .volume_percent = 0,
                                                 .has_muted = true,
                                                 .muted = false};
  bytes_t payload = {
      inner, encode(inner, sizeof(inner),
                    gizclaw_rpc_v1_SpeakerHwdWriteRequest_fields, &write)};
  gizclaw_rpc_v1_ClientMhsV0WriteRequest mhs = {
      .hwd = gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_SPEAKER,
      .payload = {.funcs.encode = put_bytes, .arg = &payload}};
  strcpy(mhs.id, "speaker.fixture");
  size_t length = encode(request, sizeof(request),
                         gizclaw_rpc_v1_ClientMhsV0WriteRequest_fields, &mhs);
  c = submit(d, H2_GIZCLAW_RPC_CLIENT_MHS_V0_WRITE, request, length);
  memset(request, 0, sizeof(request));
  view = wait_call(c);
  assert(view.result == H2_PAL_OK && !view.has_error && f.volume == 0 &&
         !f.muted);
  bytes_t applied = {0};
  gizclaw_rpc_v1_ClientMhsV0WriteResponse result = {
      .payload = {.funcs.decode = get_bytes, .arg = &applied}};
  input = pb_istream_from_buffer(view.payload.data, view.payload.len);
  assert(pb_decode(&input, gizclaw_rpc_v1_ClientMhsV0WriteResponse_fields,
                   &result));
  gizclaw_rpc_v1_SpeakerHwdWriteResponse speaker = {0};
  input = pb_istream_from_buffer(applied.data, applied.size);
  assert(pb_decode(&input, gizclaw_rpc_v1_SpeakerHwdWriteResponse_fields,
                   &speaker));
  assert(speaker.has_applied && speaker.applied.has_volume_percent &&
         speaker.applied.volume_percent == 0 && speaker.applied.has_muted &&
         !speaker.applied.muted);
  /* A later response must not overwrite a retained earlier result view. */
  uint8_t earlier[512];
  assert(view.payload.len <= sizeof(earlier));
  memcpy(earlier, view.payload.data, view.payload.len);
  write.volume_percent = 33;
  payload.size = encode(inner, sizeof(inner),
                        gizclaw_rpc_v1_SpeakerHwdWriteRequest_fields, &write);
  length = encode(request, sizeof(request),
                  gizclaw_rpc_v1_ClientMhsV0WriteRequest_fields, &mhs);
  h2_gizclaw_local_call_t* second =
      submit(d, H2_GIZCLAW_RPC_CLIENT_MHS_V0_WRITE, request, length);
  h2_gizclaw_local_result_t second_view = wait_call(second);
  assert(second_view.result == H2_PAL_OK && f.volume == 33 &&
         second_view.payload.data != view.payload.data &&
         memcmp(earlier, view.payload.data, view.payload.len) == 0);
  done(&second);
  done(&c);
  write.volume_percent = 101;
  payload.size = encode(inner, sizeof(inner),
                        gizclaw_rpc_v1_SpeakerHwdWriteRequest_fields, &write);
  length = encode(request, sizeof(request),
                  gizclaw_rpc_v1_ClientMhsV0WriteRequest_fields, &mhs);
  c = submit(d, H2_GIZCLAW_RPC_CLIENT_MHS_V0_WRITE, request, length);
  view = wait_call(c);
  assert(view.result == H2_PAL_ERR_INVALID_ARG && view.has_error &&
         view.error_code == 3 && atomic_load(&f.writes) == 2);
  done(&c);
  gizclaw_rpc_v1_ClientMhsV0ReadRequest read = {
      .hwd = gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_SPEAKER};
  strcpy(read.id, "absent.fixture");
  length = encode(request, sizeof(request),
                  gizclaw_rpc_v1_ClientMhsV0ReadRequest_fields, &read);
  c = submit(d, H2_GIZCLAW_RPC_CLIENT_MHS_V0_READ, request, length);
  view = wait_call(c);
  assert(view.result == H2_PAL_ERR_NOT_FOUND && view.has_error &&
         view.error_code == 5);
  done(&c);
  mhs.hwd = gizclaw_rpc_v1_ClientHwd_CLIENT_HWD_WIFI;
  strcpy(mhs.id, "wifi.fixture");
  length = encode(request, sizeof(request),
                  gizclaw_rpc_v1_ClientMhsV0WriteRequest_fields, &mhs);
  c = submit(d, H2_GIZCLAW_RPC_CLIENT_MHS_V0_WRITE, request, length);
  view = wait_call(c);
  assert(view.result == H2_PAL_ERR_UNSUPPORTED && view.has_error &&
         view.error_code == 12);
  done(&c);
  c = submit(d, 9999, NULL, 0);
  view = wait_call(c);
  assert(view.has_error && view.error_code == 12);
  done(&c);
  const uint8_t malformed[] = {0x0a, 0xff};
  c = submit(d, H2_GIZCLAW_RPC_CLIENT_MHS_V0_READ, malformed,
             sizeof(malformed));
  view = wait_call(c);
  assert(view.has_error && view.error_code == 3);
  done(&c);
  gizclaw_rpc_v1_ClientToolV0InvokeRequest invoke = {
      .tool = gizclaw_rpc_v1_ClientTool_CLIENT_TOOL_DEVICE_FIND};
  length = encode(request, sizeof(request),
                  gizclaw_rpc_v1_ClientToolV0InvokeRequest_fields, &invoke);
  atomic_store(&f.gate, 1);
  c = submit(d, H2_GIZCLAW_RPC_CLIENT_TOOL_V0_INVOKE, request, length);
  wait_counter(&f.entered, 1);
  h2_gizclaw_local_call_t* queued =
      submit(d, H2_GIZCLAW_RPC_CLIENT_MHS_V0_READ, request, 0);
  assert(h2_gizclaw_local_call_cancel(queued) == H2_PAL_OK);
  assert(h2_gizclaw_local_call_release(&queued) == H2_PAL_OK);
  assert(h2_gizclaw_local_call_wait(c, 1, &view) == H2_PAL_ERR_TIMEOUT);
  atomic_store(&f.gate, 0);
  view = wait_call(c);
  assert(view.result == H2_PAL_OK);
  assert(atomic_load(&f.completions) == 0);
  assert(h2_gizclaw_local_call_complete(c, H2_PAL_OK) == H2_PAL_OK);
  assert(h2_gizclaw_local_call_complete(c, H2_PAL_OK) == H2_PAL_ERR_CLOSED);
  wait_counter(&f.completions, 1);
  assert(h2_gizclaw_local_call_cancel(c) == H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_local_call_release(&c) == H2_PAL_OK);
  assert(atomic_load(&f.completion_result) == H2_PAL_OK &&
         pthread_equal(f.invoke_thread, f.completion_thread));
  atomic_store(&f.error, 1);
  c = submit(d, H2_GIZCLAW_RPC_CLIENT_TOOL_V0_INVOKE, request, length);
  view = wait_call(c);
  assert(view.result == -1234 && view.has_error);
  done(&c);
  atomic_store(&f.error, 0);
  /* A pending product response leaves discovery usable on the same owner. */
  atomic_store(&f.deferred, 1000);
  atomic_store(&f.gate, 1);
  atomic_store(&f.entered, 0);
  c = submit(d, H2_GIZCLAW_RPC_CLIENT_TOOL_V0_INVOKE, request, length);
  wait_counter(&f.entered, 1);
  second = submit(d, H2_GIZCLAW_RPC_CLIENT_TOOL_V0_LIST, NULL, 0);
  assert(wait_call(second).result == H2_PAL_OK);
  done(&second);
  assert(h2_gizclaw_local_call_wait(c, 1u, &view) == H2_PAL_ERR_TIMEOUT);
  atomic_store(&f.gate, 0);
  assert(wait_call(c).result == H2_PAL_OK);
  wait_counter(&f.deferred_closes, 1);
  done(&c);
  wait_counter(&f.completions, 2);
  atomic_store(&f.gate, 1);
  atomic_store(&f.entered, 0);
  c = submit(d, H2_GIZCLAW_RPC_CLIENT_TOOL_V0_INVOKE, request, length);
  wait_counter(&f.entered, 1);
  assert(h2_gizclaw_local_call_cancel(c) == H2_PAL_OK);
  int canceled_wait = h2_gizclaw_local_call_wait(c, 5000u, &view);
  assert(canceled_wait == H2_PAL_ERR_CLOSED ||
         (canceled_wait == H2_PAL_OK && view.result == H2_PAL_ERR_CLOSED));
  assert(h2_gizclaw_local_call_release(&c) == H2_PAL_OK);
  wait_counter(&f.deferred_closes, 2);
  assert(atomic_load(&f.deferred_close_result) == H2_PAL_ERR_CLOSED);
  atomic_store(&f.deferred, 20);
  c = submit(d, H2_GIZCLAW_RPC_CLIENT_TOOL_V0_INVOKE, request, length);
  assert(wait_call(c).result == H2_PAL_ERR_TIMEOUT);
  assert(h2_gizclaw_local_call_complete(c, H2_PAL_OK) == H2_PAL_ERR_CLOSED);
  assert(h2_gizclaw_local_call_release(&c) == H2_PAL_OK);
  wait_counter(&f.deferred_closes, 3);
  assert(atomic_load(&f.deferred_close_result) == H2_PAL_ERR_TIMEOUT);
  atomic_store(&f.deferred, 0);
  atomic_store(&f.gate, 0);
  h2_gizclaw_local_call_t* held[4];
  for (size_t i = 0; i < 4; ++i) {
    held[i] = submit(d, H2_GIZCLAW_RPC_CLIENT_TOOL_V0_LIST, NULL, 0);
    (void)wait_call(held[i]);
  }
  assert(h2_gizclaw_local_submit(d, 136, (h2_gizclaw_rpc_bytes_t){0}, 1000,
                                 &c) == H2_PAL_ERR_BUSY &&
         !c);
  assert(h2_gizclaw_service_stop(d) == H2_PAL_ERR_BUSY);
  assert(h2_gizclaw_service_deinit(d) != H2_PAL_OK);
  for (size_t i = 0; i < 4; ++i)
    assert(h2_gizclaw_local_call_release(&held[i]) == H2_PAL_OK);
  assert(h2_gizclaw_service_stop(d) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(d) == H2_PAL_OK);
  assert(atomic_load(&live_allocations) == 0);
  // Failed join keeps the Service and its existing device alive for retry.
  assert(h2_gizclaw_service_init(&setup, &d) == H2_PAL_OK);
  assert(h2_gizclaw_local_start(d) == H2_PAL_OK);
  fail_join = 1;
  assert(h2_gizclaw_service_stop(d) == H2_PAL_ERR_IO);
  assert(h2_gizclaw_service_deinit(d) != H2_PAL_OK);
  assert(h2_gizclaw_service_stop(d) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(d) == H2_PAL_OK);
  assert(atomic_load(&live_allocations) == 0);
  assert(h2_gizclaw_service_init(&setup, &d) == H2_PAL_OK);
  assert(h2_gizclaw_local_start(d) == H2_PAL_OK);
  assert(h2_gizclaw_local_retain(d) == H2_PAL_OK);
  borrow = d;
  const unsigned starts_before_network = device_starts;
  assert(h2_gizclaw_service_start(d) == H2_PAL_OK);
  assert(device_starts == starts_before_network);
  c = submit(d, H2_GIZCLAW_RPC_CLIENT_TOOL_V0_LIST, NULL, 0);
  view = wait_call(c);
  assert(view.result == H2_PAL_OK && !view.has_error);
  done(&c);
  assert(h2_gizclaw_service_stop(d) == H2_PAL_OK);
  size_t dispatched = 0;
  assert(h2_gizclaw_service_poll(d, 64u, &dispatched) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(d) == H2_PAL_ERR_BUSY);
  assert(h2_gizclaw_local_release(&borrow) == H2_PAL_OK && !borrow);
  assert(h2_gizclaw_service_deinit(d) == H2_PAL_OK);
  assert(atomic_load(&live_allocations) == 0);

  /* A headless product may register every supported tool. Discovery traverses
   * all entries, including management IDs beyond the old 27-slot storage. */
  h2_gizclaw_tool_handler_t all_tools[36];
  size_t installed = 0u;
  for (int tool_id = H2_GIZCLAW_TOOL_INFO_GET;
       tool_id <= H2_GIZCLAW_TOOL_MANAGEMENT_PASSWORD_RESET; ++tool_id) {
    if (tool_id == 25 || tool_id == 26) continue; /* Unsupported GNSS tools. */
    all_tools[installed++] = (h2_gizclaw_tool_handler_t){
        (h2_gizclaw_tool_t)tool_id, product_find, &f};
  }
  h2_gizclaw_config_t headless = config;
  headless.model = NULL;
  headless.tool_handlers = all_tools;
  headless.tool_handler_count = installed;
  h2_gizclaw_service_config_t full_setup = setup;
  full_setup.client_config = &headless;
  assert(h2_gizclaw_service_init(&full_setup, &d) == H2_PAL_OK);
  assert(h2_gizclaw_local_start(d) == H2_PAL_OK);
  c = submit(d, H2_GIZCLAW_RPC_CLIENT_TOOL_V0_LIST, NULL, 0u);
  view = wait_call(c);
  assert(view.result == H2_PAL_OK && !view.has_error);
  input = pb_istream_from_buffer(view.payload.data, view.payload.len);
  memset(&list, 0, sizeof(list));
  assert(
      pb_decode(&input, gizclaw_rpc_v1_ClientToolV0ListResponse_fields, &list));
  assert(list.tools_count == installed && list.tools_count == 36u);
  for (size_t i = 0u; i < installed; ++i)
    assert((int)list.tools[i] == (int)all_tools[i].tool);
  done(&c);
  assert(h2_gizclaw_service_stop(d) == H2_PAL_OK);
  assert(h2_gizclaw_service_deinit(d) == H2_PAL_OK);
  assert(atomic_load(&live_allocations) == 0);
  return 0;
}
