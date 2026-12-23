#include "h2_gizclaw_telemetry.h"
#include "h2_gizclaw_internal.h"
#include "h2_gizclaw_service_internal.h"

#include "gzc_common.h"
#include "gzc_telemetry.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#if defined(H2_GIZCLAW_TESTING)
static h2_gizclaw_test_telemetry_send_fn test_send;
static void* test_send_user;
static h2_gizclaw_test_ota_send_fn test_ota_send;
static void* test_ota_user;
static h2_gizclaw_test_telemetry_kv_send_fn test_kv_send;
static void* test_kv_user;
void h2_gizclaw_test_set_telemetry_kv_send(
    h2_gizclaw_test_telemetry_kv_send_fn send, void* user) {
  test_kv_send = send;
  test_kv_user = user;
}
void h2_gizclaw_test_set_ota_send(h2_gizclaw_test_ota_send_fn send,
                                  void* user) {
  test_ota_send = send;
  test_ota_user = user;
}

void h2_gizclaw_test_set_telemetry_send(h2_gizclaw_test_telemetry_send_fn send,
                                        void* user) {
  test_send = send;
  test_send_user = user;
}
#endif

static bool span_valid(h2_gizclaw_str_t value, size_t max_len) {
  return value.data != NULL && value.len > 0u && value.len <= max_len &&
         memchr(value.data, '\0', value.len) == NULL;
}

static bool network_str_present(bool has_value, h2_gizclaw_str_t value) {
  return has_value && value.len > 0u;
}

static bool digits_span_valid(h2_gizclaw_str_t value, size_t min_len,
                              size_t max_len) {
  if (value.data == NULL || value.len < min_len || value.len > max_len) {
    return false;
  }
  for (size_t index = 0u; index < value.len; ++index) {
    if (value.data[index] < '0' || value.data[index] > '9') {
      return false;
    }
  }
  return true;
}

/* The server compares the "wifi" RAT case-insensitively before rejecting
 * cellular identity, so mirror that comparison instead of a byte match. */
static bool network_rat_is_wifi(h2_gizclaw_str_t rat) {
  static const char wifi[] = "wifi";
  if (rat.data == NULL || rat.len != sizeof(wifi) - 1u) {
    return false;
  }
  for (size_t index = 0u; index < rat.len; ++index) {
    char value = rat.data[index];
    if (value >= 'A' && value <= 'Z') {
      value = (char)(value - 'A' + 'a');
    }
    if (value != wifi[index]) {
      return false;
    }
  }
  return true;
}

static bool battery_valid(const h2_gizclaw_telemetry_battery_t* value) {
  if (!value->has_percent && !value->has_charging && !value->has_voltage_mv) {
    return false;
  }
  return (!value->has_percent ||
          (isfinite(value->percent) && value->percent >= 0.0 &&
           value->percent <= 100.0)) &&
         (!value->has_voltage_mv ||
          (isfinite(value->voltage_mv) && value->voltage_mv >= 0.0));
}

static bool gnss_valid(const h2_gizclaw_telemetry_gnss_t* value) {
  return isfinite(value->latitude) && value->latitude >= -90.0 &&
         value->latitude <= 90.0 && isfinite(value->longitude) &&
         value->longitude >= -180.0 && value->longitude <= 180.0 &&
         (!value->has_altitude_m || isfinite(value->altitude_m)) &&
         (!value->has_accuracy_m ||
          (isfinite(value->accuracy_m) && value->accuracy_m >= 0.0));
}

static bool network_valid(const h2_gizclaw_telemetry_network_t* value) {
  const bool has_imei = network_str_present(value->has_imei, value->imei);
  const bool has_imsi = network_str_present(value->has_imsi, value->imsi);
  if (!value->has_rssi_dbm && !value->has_signal_level && !value->has_rat &&
      !value->has_operator_name && !value->has_connected && !has_imei &&
      !has_imsi) {
    return false;
  }
  if ((has_imei || has_imsi) && value->has_rat &&
      network_rat_is_wifi(value->rat)) {
    return false;
  }
  if (has_imei && !digits_span_valid(value->imei, H2_GIZCLAW_TELEMETRY_IMEI_LEN,
                                     H2_GIZCLAW_TELEMETRY_IMEI_LEN)) {
    return false;
  }
  if (has_imsi &&
      !digits_span_valid(value->imsi, H2_GIZCLAW_TELEMETRY_IMSI_MIN_LEN,
                         H2_GIZCLAW_TELEMETRY_IMSI_MAX_LEN)) {
    return false;
  }
  return (!value->has_rssi_dbm || isfinite(value->rssi_dbm)) &&
         (!value->has_signal_level ||
          (isfinite(value->signal_level) && value->signal_level >= 0.0 &&
           value->signal_level <= 4.0)) &&
         (!value->has_rat ||
          span_valid(value->rat, H2_GIZCLAW_TELEMETRY_TOKEN_MAX)) &&
         (!value->has_operator_name ||
          span_valid(value->operator_name, H2_GIZCLAW_TELEMETRY_TOKEN_MAX));
}

static bool system_valid(const h2_gizclaw_telemetry_system_t* value) {
  if (!value->has_uptime_seconds && !value->has_free_memory_bytes &&
      !value->has_temperature_c && !value->has_firmware_version &&
      !value->has_software_version && !value->has_hardware_version) {
    return false;
  }
  return (!value->has_uptime_seconds ||
          (isfinite(value->uptime_seconds) && value->uptime_seconds >= 0.0)) &&
         (!value->has_free_memory_bytes ||
          (isfinite(value->free_memory_bytes) &&
           value->free_memory_bytes >= 0.0)) &&
         (!value->has_temperature_c || isfinite(value->temperature_c)) &&
         (!value->has_firmware_version ||
          span_valid(value->firmware_version,
                     H2_GIZCLAW_TELEMETRY_VERSION_MAX)) &&
         (!value->has_software_version ||
          span_valid(value->software_version,
                     H2_GIZCLAW_TELEMETRY_VERSION_MAX)) &&
         (!value->has_hardware_version ||
          span_valid(value->hardware_version,
                     H2_GIZCLAW_TELEMETRY_VERSION_MAX));
}

static bool span_equals(h2_gizclaw_str_t value, const char* expected) {
  const size_t len = strlen(expected);
  return value.data != NULL && value.len == len &&
         memcmp(value.data, expected, len) == 0;
}

static bool audioplayer_valid(const h2_gizclaw_telemetry_audioplayer_t* v) {
  const bool is_stopped = span_equals(v->state, "stopped");
  const bool is_buffering = span_equals(v->state, "buffering");
  const bool is_playing = span_equals(v->state, "playing");
  const bool is_ended = span_equals(v->state, "ended");
  const bool is_error = span_equals(v->state, "error");
  const bool valid_state =
      is_stopped || is_buffering || is_playing || is_ended || is_error;
  const bool valid_repeat = span_equals(v->repeat, "off") ||
                            span_equals(v->repeat, "one") ||
                            span_equals(v->repeat, "all");
  const uint64_t max_exact_integer = (1ull << 53) - 1ull;
  return valid_state && valid_repeat && v->playlist_length <= 32u &&
         (!v->has_current_index || v->current_index < v->playlist_length) &&
         ((!is_playing && !is_buffering) || v->has_current_index) &&
         v->position_ms <= max_exact_integer &&
         (!v->has_duration_ms || (v->duration_ms <= max_exact_integer &&
                                  v->position_ms <= v->duration_ms)) &&
         (is_error || (!v->has_error_code && !v->has_error_message)) &&
         (!v->has_error_code || span_valid(v->error_code, 128u)) &&
         (!v->has_error_message || span_valid(v->error_message, 512u));
}

static bool ota_valid(const h2_gizclaw_telemetry_ota_t* v) {
  return v->state >= H2_GIZCLAW_OTA_STATE_STARTED &&
         v->state <= H2_GIZCLAW_OTA_STATE_FAILED &&
         span_valid(v->update_id, 128u) &&
         (!v->has_target_version || span_valid(v->target_version, 96u)) &&
         (!v->has_download_percent ||
          (isfinite(v->download_percent) && v->download_percent >= 0.0 &&
           v->download_percent <= 100.0)) &&
         (!v->has_error_code || span_valid(v->error_code, 128u)) &&
         (!v->has_error_message || span_valid(v->error_message, 512u));
}

/* Mirrors telemetry_activity_is_valid() in the SDK and the activity pattern of
 * the server's peer_status.json: 1 to H2_GIZCLAW_TELEMETRY_ACTIVITY_ID_MAX
 * bytes, first byte [a-z0-9], the rest [a-z0-9_.-]. */
static bool activity_id_valid(h2_gizclaw_str_t id) {
  if (!span_valid(id, H2_GIZCLAW_TELEMETRY_ACTIVITY_ID_MAX)) return false;
  for (size_t index = 0u; index < id.len; ++index) {
    const char value = id.data[index];
    if ((value >= 'a' && value <= 'z') || (value >= '0' && value <= '9'))
      continue;
    if (index > 0u && (value == '_' || value == '.' || value == '-')) continue;
    return false;
  }
  return true;
}

static bool activity_valid(const h2_gizclaw_telemetry_activity_t* value) {
  return activity_id_valid(value->activity) &&
         (!value->has_detail || value->detail.len == 0u ||
          span_valid(value->detail, H2_GIZCLAW_TELEMETRY_ACTIVITY_DETAIL_MAX));
}

/* An empty detail span carries nothing, so it is dropped instead of being sent
 * as an empty string, matching how an empty cellular identity is treated. */
static bool activity_detail_present(const h2_gizclaw_telemetry_activity_t* v) {
  return v->has_detail && v->detail.len > 0u;
}

static bool observation_valid(
    const h2_gizclaw_telemetry_observation_t* observation) {
  switch (observation->kind) {
    case H2_GIZCLAW_TELEMETRY_BATTERY:
      return battery_valid(&observation->value.battery);
    case H2_GIZCLAW_TELEMETRY_GNSS:
      return gnss_valid(&observation->value.gnss);
    case H2_GIZCLAW_TELEMETRY_NETWORK:
      return network_valid(&observation->value.network);
    case H2_GIZCLAW_TELEMETRY_AUDIOPLAYER:
      return audioplayer_valid(&observation->value.audioplayer);
    case H2_GIZCLAW_TELEMETRY_OTA:
      return ota_valid(&observation->value.ota);
    case H2_GIZCLAW_TELEMETRY_SYSTEM:
      return system_valid(&observation->value.system);
    case H2_GIZCLAW_TELEMETRY_ACTIVITY:
      return activity_valid(&observation->value.activity);
    default:
      return false;
  }
}

static gzc_str_t to_gzc_str(h2_gizclaw_str_t value) {
  return gzc_str_from_parts(value.data, value.len);
}

/* Library kinds are not SDK kinds: OTA is library-only (the SDK carries it on
 * its dedicated frame API) and the SDK reuses 6 for ACTIVITY, so the two spaces
 * are bridged here and never by a cast. OTA is unreachable because the OTA
 * frame is handled before the batch path; it maps to 0, which the SDK encoder
 * rejects, rather than to an unrelated kind. */
static gzc_telemetry_observation_kind_t sdk_kind(
    h2_gizclaw_telemetry_kind_t kind) {
  switch (kind) {
    case H2_GIZCLAW_TELEMETRY_BATTERY:
      return GZC_TELEMETRY_OBSERVATION_BATTERY;
    case H2_GIZCLAW_TELEMETRY_GNSS:
      return GZC_TELEMETRY_OBSERVATION_GNSS;
    case H2_GIZCLAW_TELEMETRY_NETWORK:
      return GZC_TELEMETRY_OBSERVATION_NETWORK;
    case H2_GIZCLAW_TELEMETRY_SYSTEM:
      return GZC_TELEMETRY_OBSERVATION_SYSTEM;
    case H2_GIZCLAW_TELEMETRY_AUDIOPLAYER:
      return GZC_TELEMETRY_OBSERVATION_AUDIOPLAYER;
    case H2_GIZCLAW_TELEMETRY_ACTIVITY:
      return GZC_TELEMETRY_OBSERVATION_ACTIVITY;
    default:
      return (gzc_telemetry_observation_kind_t)0;
  }
}

static void map_observation(const h2_gizclaw_telemetry_observation_t* source,
                            gzc_telemetry_observation_t* target) {
  memset(target, 0, sizeof(*target));
  target->observed_at_delta_ms = source->observed_at_delta_ms;
  target->kind = sdk_kind(source->kind);
  switch (source->kind) {
    case H2_GIZCLAW_TELEMETRY_BATTERY:
      target->battery.has_percent = source->value.battery.has_percent;
      target->battery.percent = source->value.battery.percent;
      target->battery.has_charging = source->value.battery.has_charging;
      target->battery.charging = source->value.battery.charging;
      target->battery.has_voltage_mv = source->value.battery.has_voltage_mv;
      target->battery.voltage_mv = source->value.battery.voltage_mv;
      break;
    case H2_GIZCLAW_TELEMETRY_GNSS:
      target->gnss.latitude = source->value.gnss.latitude;
      target->gnss.longitude = source->value.gnss.longitude;
      target->gnss.has_altitude_m = source->value.gnss.has_altitude_m;
      target->gnss.altitude_m = source->value.gnss.altitude_m;
      target->gnss.has_accuracy_m = source->value.gnss.has_accuracy_m;
      target->gnss.accuracy_m = source->value.gnss.accuracy_m;
      break;
    case H2_GIZCLAW_TELEMETRY_NETWORK:
      target->network.has_rssi_dbm = source->value.network.has_rssi_dbm;
      target->network.rssi_dbm = source->value.network.rssi_dbm;
      target->network.has_signal_level = source->value.network.has_signal_level;
      target->network.signal_level = source->value.network.signal_level;
      target->network.has_rat = source->value.network.has_rat;
      target->network.rat = to_gzc_str(source->value.network.rat);
      target->network.has_operator_name =
          source->value.network.has_operator_name;
      target->network.operator_name =
          to_gzc_str(source->value.network.operator_name);
      target->network.has_connected = source->value.network.has_connected;
      target->network.connected = source->value.network.connected;
      target->network.has_imei = network_str_present(
          source->value.network.has_imei, source->value.network.imei);
      target->network.imei = to_gzc_str(source->value.network.imei);
      target->network.has_imsi = network_str_present(
          source->value.network.has_imsi, source->value.network.imsi);
      target->network.imsi = to_gzc_str(source->value.network.imsi);
      break;
    case H2_GIZCLAW_TELEMETRY_SYSTEM:
      target->system.has_uptime_seconds =
          source->value.system.has_uptime_seconds;
      target->system.uptime_seconds = source->value.system.uptime_seconds;
      target->system.has_free_memory_bytes =
          source->value.system.has_free_memory_bytes;
      target->system.free_memory_bytes = source->value.system.free_memory_bytes;
      target->system.has_temperature_c = source->value.system.has_temperature_c;
      target->system.temperature_c = source->value.system.temperature_c;
      target->system.has_firmware_version =
          source->value.system.has_firmware_version;
      target->system.firmware_version =
          to_gzc_str(source->value.system.firmware_version);
      target->system.has_software_version =
          source->value.system.has_software_version;
      target->system.software_version =
          to_gzc_str(source->value.system.software_version);
      target->system.has_hardware_version =
          source->value.system.has_hardware_version;
      target->system.hardware_version =
          to_gzc_str(source->value.system.hardware_version);
      break;
    case H2_GIZCLAW_TELEMETRY_AUDIOPLAYER:
      target->audioplayer.state = to_gzc_str(source->value.audioplayer.state);
      target->audioplayer.has_current_index =
          source->value.audioplayer.has_current_index;
      target->audioplayer.current_index =
          source->value.audioplayer.current_index;
      target->audioplayer.position_ms = source->value.audioplayer.position_ms;
      target->audioplayer.has_duration_ms =
          source->value.audioplayer.has_duration_ms;
      target->audioplayer.duration_ms = source->value.audioplayer.duration_ms;
      target->audioplayer.repeat = to_gzc_str(source->value.audioplayer.repeat);
      target->audioplayer.playlist_length =
          source->value.audioplayer.playlist_length;
      target->audioplayer.playlist_revision =
          source->value.audioplayer.playlist_revision;
      target->audioplayer.has_error_code =
          source->value.audioplayer.has_error_code;
      target->audioplayer.error_code =
          to_gzc_str(source->value.audioplayer.error_code);
      target->audioplayer.has_error_message =
          source->value.audioplayer.has_error_message;
      target->audioplayer.error_message =
          to_gzc_str(source->value.audioplayer.error_message);
      break;
    case H2_GIZCLAW_TELEMETRY_ACTIVITY:
      target->activity.activity = to_gzc_str(source->value.activity.activity);
      target->activity.has_detail =
          activity_detail_present(&source->value.activity);
      target->activity.detail = to_gzc_str(source->value.activity.detail);
      break;
    default:
      break;
  }
}

static int result_from_gzc(int result) {
  switch (result) {
    case GZC_OK:
      return H2_PAL_OK;
    case GZC_ERR_INVALID_ARGUMENT:
      return H2_PAL_ERR_INVALID_ARG;
    case GZC_ERR_NO_MEMORY:
      return H2_PAL_ERR_NO_MEMORY;
    case GZC_ERR_TIMEOUT:
      return H2_PAL_ERR_TIMEOUT;
    case GZC_ERR_WOULD_BLOCK:
      return H2_PAL_ERR_WOULD_BLOCK;
    case GZC_ERR_CLOSED:
      return H2_PAL_ERR_CLOSED;
    case GZC_ERR_UNSUPPORTED:
      return H2_PAL_ERR_UNSUPPORTED;
    default:
      return H2_PAL_ERR_IO;
  }
}

static int telemetry_send_on_net(h2_gizclaw_client_t* client,
                                 const h2_gizclaw_telemetry_frame_t* frame) {
  if (client == NULL || frame == NULL || frame->sequence == 0u ||
      frame->observations == NULL || frame->observation_count == 0u ||
      frame->observation_count > H2_GIZCLAW_TELEMETRY_MAX_OBSERVATIONS) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  if (frame->observations[0].kind == H2_GIZCLAW_TELEMETRY_OTA) {
    if (frame->observation_count != 1u ||
        !observation_valid(&frame->observations[0]))
      return H2_PAL_ERR_INVALID_ARG;
    const h2_gizclaw_telemetry_ota_t* v = &frame->observations[0].value.ota;
    const gzc_telemetry_ota_frame_t mapped = {
        .sequence = frame->sequence,
        .observed_at_unix_ms = frame->observed_at_unix_ms,
        .observed_at_delta_ms = frame->observations[0].observed_at_delta_ms,
        .ota =
            {
                .state = (gzc_ota_state_t)v->state,
                .update_id = to_gzc_str(v->update_id),
                .has_target_version = v->has_target_version,
                .target_version = to_gzc_str(v->target_version),
                .has_download_percent = v->has_download_percent,
                .download_percent = v->download_percent,
                .has_error_code = v->has_error_code,
                .error_code = to_gzc_str(v->error_code),
                .has_error_message = v->has_error_message,
                .error_message = to_gzc_str(v->error_message),
            },
    };
#if defined(H2_GIZCLAW_TESTING)
    if (test_ota_send)
      return result_from_gzc(test_ota_send(test_ota_user, &mapped));
#endif
    gzc_client_t* gzc = h2_gizclaw_client_gzc_internal(client);
    if (gzc == NULL) return H2_PAL_ERR_INVALID_STATE;
    return result_from_gzc(gzc_client_send_ota_telemetry(gzc, &mapped));
  }
  gzc_telemetry_observation_t
      observations[H2_GIZCLAW_TELEMETRY_MAX_OBSERVATIONS];
  for (size_t index = 0u; index < frame->observation_count; ++index) {
    if (frame->observations[index].kind == H2_GIZCLAW_TELEMETRY_OTA ||
        !observation_valid(&frame->observations[index]))
      return H2_PAL_ERR_INVALID_ARG;
    map_observation(&frame->observations[index], &observations[index]);
  }
  const gzc_telemetry_frame_t mapped = {
      .sequence = frame->sequence,
      .observed_at_unix_ms = frame->observed_at_unix_ms,
      .observations = observations,
      .observation_count = frame->observation_count,
  };
#if defined(H2_GIZCLAW_TESTING)
  if (test_send != NULL)
    return result_from_gzc(test_send(test_send_user, &mapped));
#endif
  gzc_client_t* gzc = h2_gizclaw_client_gzc_internal(client);
  if (gzc == NULL) return H2_PAL_ERR_INVALID_STATE;
  return result_from_gzc(gzc_client_send_telemetry(gzc, &mapped));
}

#if defined(H2_GIZCLAW_TESTING)
int h2_gizclaw_test_telemetry_send(h2_gizclaw_client_t* client,
                                   const h2_gizclaw_telemetry_frame_t* frame) {
  return telemetry_send_on_net(client, frame);
}
#endif

/* Names the field and its length so a product can find the offending value in
 * its own code. The id and the detail are never logged: detail is product
 * display text and the server contract forbids secrets in it, so the library
 * does not decide it is safe to print. */
static void log_rejected_activity(
    h2_gizclaw_service_t* service,
    const h2_gizclaw_telemetry_observation_t* observation) {
  if (observation->kind != H2_GIZCLAW_TELEMETRY_ACTIVITY) return;
  const h2_gizclaw_telemetry_activity_t* value = &observation->value.activity;
  const bool id_bad = !activity_id_valid(value->activity);
  char message[96];
  (void)snprintf(message, sizeof(message),
                 "telemetry activity rejected field=%s len=%zu",
                 id_bad ? "activity" : "detail",
                 id_bad ? value->activity.len : value->detail.len);
  (void)h2_pal_log_write(service->client_config.log, H2_PAL_LOG_WARN, "gizclaw",
                         message);
}

typedef struct h2_gizclaw_telemetry_request {
  const h2_pal_mem_api_t* allocator;
  h2_gizclaw_telemetry_frame_t frame;
  h2_gizclaw_telemetry_observation_t
      observations[H2_GIZCLAW_TELEMETRY_MAX_OBSERVATIONS];
  size_t strings_capacity;
  size_t strings_used;
  char strings[];
} h2_gizclaw_telemetry_request_t;

static h2_pal_result_t telemetry_copy_span(
    h2_gizclaw_telemetry_request_t* request, h2_gizclaw_str_t source,
    h2_gizclaw_str_t* out) {
  if (source.data == NULL || source.len == 0u ||
      source.len >= request->strings_capacity - request->strings_used)
    return H2_PAL_ERR_INVALID_ARG;
  char* target = request->strings + request->strings_used;
  request->strings_used += source.len + 1u;
  memcpy(target, source.data, source.len);
  target[source.len] = '\0';
  *out = (h2_gizclaw_str_t){.data = target, .len = source.len};
  return H2_PAL_OK;
}

static h2_pal_result_t telemetry_copy_frame(
    h2_gizclaw_telemetry_request_t* request,
    const h2_gizclaw_telemetry_frame_t* frame) {
  if (frame == NULL || frame->sequence == 0u || frame->observations == NULL ||
      frame->observation_count == 0u ||
      frame->observation_count > H2_GIZCLAW_TELEMETRY_MAX_OBSERVATIONS)
    return H2_PAL_ERR_INVALID_ARG;
  request->frame = *frame;
  request->frame.observations = request->observations;
  memcpy(request->observations, frame->observations,
         frame->observation_count * sizeof(request->observations[0]));
  for (size_t index = 0u; index < frame->observation_count; ++index) {
    h2_gizclaw_telemetry_observation_t* observation =
        &request->observations[index];
    if (!observation_valid(observation) ||
        (observation->kind == H2_GIZCLAW_TELEMETRY_OTA &&
         frame->observation_count != 1u))
      return H2_PAL_ERR_INVALID_ARG;
    if (observation->kind == H2_GIZCLAW_TELEMETRY_AUDIOPLAYER ||
        observation->kind == H2_GIZCLAW_TELEMETRY_OTA) {
      h2_gizclaw_str_t* texts[4];
      bool present[4];
      if (observation->kind == H2_GIZCLAW_TELEMETRY_AUDIOPLAYER) {
        h2_gizclaw_telemetry_audioplayer_t* v = &observation->value.audioplayer;
        texts[0] = &v->state;
        texts[1] = &v->repeat;
        texts[2] = &v->error_code;
        texts[3] = &v->error_message;
        present[0] = true;
        present[1] = true;
        present[2] = v->has_error_code;
        present[3] = v->has_error_message;
      } else {
        h2_gizclaw_telemetry_ota_t* v = &observation->value.ota;
        texts[0] = &v->update_id;
        texts[1] = &v->target_version;
        texts[2] = &v->error_code;
        texts[3] = &v->error_message;
        present[0] = true;
        present[1] = v->has_target_version;
        present[2] = v->has_error_code;
        present[3] = v->has_error_message;
      }
      for (size_t i = 0; i < 4; ++i) {
        if (present[i]) {
          if (telemetry_copy_span(request, *texts[i], texts[i]) != H2_PAL_OK)
            return H2_PAL_ERR_INVALID_ARG;
        } else {
          *texts[i] = (h2_gizclaw_str_t){0};
        }
      }
    }
    if (observation->kind == H2_GIZCLAW_TELEMETRY_ACTIVITY) {
      h2_gizclaw_telemetry_activity_t* v = &observation->value.activity;
      if (telemetry_copy_span(request, v->activity, &v->activity) != H2_PAL_OK)
        return H2_PAL_ERR_INVALID_ARG;
      v->has_detail = activity_detail_present(v);
      if (v->has_detail) {
        if (telemetry_copy_span(request, v->detail, &v->detail) != H2_PAL_OK)
          return H2_PAL_ERR_INVALID_ARG;
      } else {
        v->detail = (h2_gizclaw_str_t){0};
      }
    }
    if (observation->kind == H2_GIZCLAW_TELEMETRY_NETWORK) {
      h2_gizclaw_telemetry_network_t* network = &observation->value.network;
      if (network->has_rat && telemetry_copy_span(request, network->rat,
                                                  &network->rat) != H2_PAL_OK)
        return H2_PAL_ERR_INVALID_ARG;
      if (network->has_operator_name &&
          telemetry_copy_span(request, network->operator_name,
                              &network->operator_name) != H2_PAL_OK)
        return H2_PAL_ERR_INVALID_ARG;
      /* An empty identity span is equivalent to an unset field, so drop it
       * instead of copying it into the request. */
      network->has_imei = network_str_present(network->has_imei, network->imei);
      network->has_imsi = network_str_present(network->has_imsi, network->imsi);
      if (network->has_imei && telemetry_copy_span(request, network->imei,
                                                   &network->imei) != H2_PAL_OK)
        return H2_PAL_ERR_INVALID_ARG;
      if (network->has_imsi && telemetry_copy_span(request, network->imsi,
                                                   &network->imsi) != H2_PAL_OK)
        return H2_PAL_ERR_INVALID_ARG;
    } else if (observation->kind == H2_GIZCLAW_TELEMETRY_SYSTEM) {
      const h2_gizclaw_str_t sources[3] = {
          observation->value.system.firmware_version,
          observation->value.system.software_version,
          observation->value.system.hardware_version,
      };
      h2_gizclaw_str_t* targets[3] = {
          &observation->value.system.firmware_version,
          &observation->value.system.software_version,
          &observation->value.system.hardware_version,
      };
      const bool present[3] = {
          observation->value.system.has_firmware_version,
          observation->value.system.has_software_version,
          observation->value.system.has_hardware_version,
      };
      for (size_t text = 0u; text < 3u; ++text) {
        if (present[text] && telemetry_copy_span(request, sources[text],
                                                 targets[text]) != H2_PAL_OK)
          return H2_PAL_ERR_INVALID_ARG;
      }
    }
  }
  return H2_PAL_OK;
}

static h2_pal_result_t telemetry_run(
    void* user, h2_gizclaw_client_t* client,
    const h2_gizclaw_cancel_token_t* cancel_token) {
  if (h2_gizclaw_cancel_requested(cancel_token)) return H2_PAL_ERR_CLOSED;
  h2_gizclaw_telemetry_request_t* request = user;
  return (h2_pal_result_t)telemetry_send_on_net(client, &request->frame);
}

static const char telemetry_tag;

static void telemetry_destroy(void* context) {
  h2_gizclaw_telemetry_request_t* request = context;
  h2_pal_mem_free(request->allocator, request);
}

h2_pal_result_t h2_gizclaw_req_create_telemetry_send(
    h2_gizclaw_service_t* service, uint64_t identity,
    const h2_gizclaw_telemetry_frame_t* frame, uint32_t timeout_ms,
    h2_gizclaw_req_t** out_request) {
  if (out_request != NULL) *out_request = NULL;
  if (service == NULL || out_request == NULL || timeout_ms == 0u ||
      timeout_ms > INT32_MAX)
    return H2_PAL_ERR_INVALID_ARG;
  if (frame == NULL || frame->observations == NULL ||
      frame->observation_count == 0 ||
      frame->observation_count > H2_GIZCLAW_TELEMETRY_MAX_OBSERVATIONS)
    return H2_PAL_ERR_INVALID_ARG;
  size_t strings_capacity = 0;
  for (size_t i = 0; i < frame->observation_count; ++i) {
    if (!observation_valid(&frame->observations[i])) {
      log_rejected_activity(service, &frame->observations[i]);
      return H2_PAL_ERR_INVALID_ARG;
    }
    switch (frame->observations[i].kind) {
      case H2_GIZCLAW_TELEMETRY_NETWORK:
        strings_capacity +=
            2u * 97u + 2u * (H2_GIZCLAW_TELEMETRY_IMEI_LEN + 1u);
        break;
      case H2_GIZCLAW_TELEMETRY_SYSTEM:
        strings_capacity += 3u * 97u;
        break;
      case H2_GIZCLAW_TELEMETRY_AUDIOPLAYER:
        strings_capacity += 17u + 5u + 129u + 513u;
        break;
      case H2_GIZCLAW_TELEMETRY_OTA:
        strings_capacity += 4u * 513u;
        break;
      case H2_GIZCLAW_TELEMETRY_ACTIVITY:
        strings_capacity += (H2_GIZCLAW_TELEMETRY_ACTIVITY_ID_MAX + 1u) +
                            (H2_GIZCLAW_TELEMETRY_ACTIVITY_DETAIL_MAX + 1u);
        break;
      default:
        break;
    }
  }
  const h2_pal_mem_api_t* allocator = service->client_config.allocator;
  h2_gizclaw_telemetry_request_t* request =
      h2_pal_mem_alloc(allocator, sizeof(*request) + strings_capacity);
  if (request == NULL) return H2_PAL_ERR_NO_MEMORY;
  memset(request, 0, sizeof(*request));
  request->allocator = allocator;
  request->strings_capacity = strings_capacity;
  h2_pal_result_t rc = telemetry_copy_frame(request, frame);
  if (rc == H2_PAL_OK)
    rc = h2_gizclaw_req_create_send_internal(
        service, identity, timeout_ms, &telemetry_tag, telemetry_run,
        telemetry_destroy, request, out_request);
  if (rc != H2_PAL_OK) telemetry_destroy(request);
  return rc;
}

h2_pal_result_t h2_gizclaw_resp_parse_telemetry_send(
    const h2_gizclaw_req_t* request) {
  const void* context = NULL;
  return h2_gizclaw_req_context_internal(request, &telemetry_tag, &context);
}

h2_pal_result_t h2_gizclaw_rpc_telemetry_send(
    h2_gizclaw_service_t* service, const h2_gizclaw_telemetry_frame_t* frame,
    uint32_t timeout_ms) {
  h2_gizclaw_req_t* request = NULL;
  h2_pal_result_t rc = h2_gizclaw_req_create_telemetry_send(
      service, 0u, frame, timeout_ms, &request);
  if (rc == H2_PAL_OK) rc = h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL);
  if (rc == H2_PAL_OK)
    rc = h2_gizclaw_req_wait(request, H2_PAL_SYNC_WAIT_FOREVER);
  if (rc == H2_PAL_OK) rc = h2_gizclaw_resp_parse_telemetry_send(request);
  h2_gizclaw_req_release(request);
  return rc;
}

#define ASSERT_KV_LIMIT(name)                                     \
  _Static_assert(H2_GIZCLAW_TELEMETRY_KV_##name == GZC_KV_##name, \
                 "GizClaw KV telemetry limit drift")
ASSERT_KV_LIMIT(KEY_MAX_BYTES);
ASSERT_KV_LIMIT(VALUE_MAX_BYTES);
ASSERT_KV_LIMIT(FRAME_MAX_ENTRIES);
ASSERT_KV_LIMIT(FRAME_MAX_BYTES);
ASSERT_KV_LIMIT(STORED_MAX_KEYS);
ASSERT_KV_LIMIT(STORED_MAX_BYTES);
#undef ASSERT_KV_LIMIT

typedef struct telemetry_kv_request {
  const h2_pal_mem_api_t* allocator;
  gzc_telemetry_kv_frame_t frame;
  gzc_telemetry_kv_t entries[H2_GIZCLAW_TELEMETRY_KV_FRAME_MAX_ENTRIES];
  char strings[];
} telemetry_kv_request_t;

static const char telemetry_kv_tag;

static void* kv_malloc(void* user, size_t size) {
  h2_gizclaw_service_t* service = user;
  return h2_pal_mem_alloc(service->client_config.allocator, size);
}

static void* kv_realloc(void* user, void* pointer, size_t size) {
  h2_gizclaw_service_t* service = user;
  return h2_pal_mem_realloc(service->client_config.allocator, pointer, size);
}

static void kv_free(void* user, void* pointer) {
  h2_gizclaw_service_t* service = user;
  h2_pal_mem_free(service->client_config.allocator, pointer);
}

static void telemetry_kv_destroy(void* context) {
  telemetry_kv_request_t* request = context;
  h2_pal_mem_free(request->allocator, request);
}

static h2_pal_result_t telemetry_kv_run(
    void* user, h2_gizclaw_client_t* client,
    const h2_gizclaw_cancel_token_t* cancel_token) {
  if (h2_gizclaw_cancel_requested(cancel_token)) return H2_PAL_ERR_CLOSED;
  telemetry_kv_request_t* request = user;
#if defined(H2_GIZCLAW_TESTING)
  if (test_kv_send != NULL)
    return result_from_gzc(test_kv_send(test_kv_user, &request->frame));
#endif
  gzc_client_t* gzc = h2_gizclaw_client_gzc_internal(client);
  if (gzc == NULL) return H2_PAL_ERR_INVALID_STATE;
  return result_from_gzc(gzc_client_send_kv_telemetry(gzc, &request->frame));
}

h2_pal_result_t h2_gizclaw_req_create_telemetry_kv_send(
    h2_gizclaw_service_t* service, uint64_t identity,
    const h2_gizclaw_telemetry_kv_frame_t* frame, uint32_t timeout_ms,
    h2_gizclaw_req_t** out_request) {
  if (out_request != NULL) *out_request = NULL;
  if (service == NULL || out_request == NULL || timeout_ms == 0u ||
      timeout_ms > INT32_MAX || frame == NULL || frame->sequence == 0u ||
      frame->observed_at_unix_ms < 0 || frame->entries == NULL ||
      frame->entry_count == 0u ||
      frame->entry_count > H2_GIZCLAW_TELEMETRY_KV_FRAME_MAX_ENTRIES)
    return H2_PAL_ERR_INVALID_ARG;
  gzc_telemetry_kv_t entries[H2_GIZCLAW_TELEMETRY_KV_FRAME_MAX_ENTRIES];
  size_t strings_size = 0u;
  for (size_t i = 0u; i < frame->entry_count; ++i) {
    const h2_gizclaw_telemetry_kv_t* entry = &frame->entries[i];
    if (entry->key.len > H2_GIZCLAW_TELEMETRY_KV_KEY_MAX_BYTES ||
        entry->json_value.len > H2_GIZCLAW_TELEMETRY_KV_VALUE_MAX_BYTES)
      return H2_PAL_ERR_INVALID_ARG;
    entries[i] = (gzc_telemetry_kv_t){
        .observed_at_delta_ms = entry->observed_at_delta_ms,
        .key = to_gzc_str(entry->key),
        .json_value = to_gzc_str(entry->json_value),
        .delete_key = entry->delete_key};
    strings_size += entry->key.len + entry->json_value.len;
  }
  gzc_telemetry_kv_frame_t mapped = {
      .sequence = frame->sequence,
      .observed_at_unix_ms = frame->observed_at_unix_ms == 0
                                 ? INT64_MAX
                                 : frame->observed_at_unix_ms,
      .entries = entries,
      .entry_count = frame->entry_count};
  const gzc_platform_t platform = {.userdata = service,
                                   .malloc = kv_malloc,
                                   .realloc = kv_realloc,
                                   .free = kv_free};
  gzc_buf_t payload;
  gzc_buf_init(&payload);
  h2_pal_result_t rc = result_from_gzc(
      gzc_telemetry_encode_kv_frame(&mapped, &platform, &payload));
  gzc_buf_free(&payload, &platform);
  if (rc != H2_PAL_OK) return rc;
  telemetry_kv_request_t* request =
      kv_malloc(service, sizeof(*request) + strings_size);
  if (request == NULL) return H2_PAL_ERR_NO_MEMORY;
  request->allocator = service->client_config.allocator;
  request->frame = mapped;
  request->frame.observed_at_unix_ms = frame->observed_at_unix_ms;
  request->frame.entries = request->entries;
  char* cursor = request->strings;
  for (size_t i = 0u; i < frame->entry_count; ++i) {
    request->entries[i] = entries[i];
    memcpy(cursor, entries[i].key.data, entries[i].key.len);
    request->entries[i].key.data = cursor;
    cursor += entries[i].key.len;
    if (!entries[i].delete_key) {
      memcpy(cursor, entries[i].json_value.data, entries[i].json_value.len);
      request->entries[i].json_value.data = cursor;
      cursor += entries[i].json_value.len;
    } else {
      request->entries[i].json_value = (gzc_str_t){0};
    }
  }
  rc = h2_gizclaw_req_create_send_internal(
      service, identity, timeout_ms, &telemetry_kv_tag, telemetry_kv_run,
      telemetry_kv_destroy, request, out_request);
  if (rc != H2_PAL_OK) telemetry_kv_destroy(request);
  return rc;
}

h2_pal_result_t h2_gizclaw_resp_parse_telemetry_kv_send(
    const h2_gizclaw_req_t* request) {
  const void* context = NULL;
  return h2_gizclaw_req_context_internal(request, &telemetry_kv_tag, &context);
}

h2_pal_result_t h2_gizclaw_rpc_telemetry_kv_send(
    h2_gizclaw_service_t* service, const h2_gizclaw_telemetry_kv_frame_t* frame,
    uint32_t timeout_ms) {
  h2_gizclaw_req_t* request = NULL;
  h2_pal_result_t rc = h2_gizclaw_req_create_telemetry_kv_send(
      service, 0u, frame, timeout_ms, &request);
  if (rc == H2_PAL_OK) rc = h2_gizclaw_req_do(request, NULL, NULL, NULL, NULL);
  if (rc == H2_PAL_OK)
    rc = h2_gizclaw_req_wait(request, H2_PAL_SYNC_WAIT_FOREVER);
  if (rc == H2_PAL_OK) rc = h2_gizclaw_resp_parse_telemetry_kv_send(request);
  h2_gizclaw_req_release(request);
  return rc;
}
