#include "h2_esp_board.h"
#include "h2_esp_board_private.h"
#include "h2_esp_board_config.h"
#include "h2_esp_zero_esp_board_internal.h"
#include "h2_esp_nfc_fm175xx.h"
#include <assert.h>

static const h2_pal_periph_id_t reader_id = H2_ZERO_ESP_NFC_READER_ID;
static const h2_pal_mem_api_t allocator = {0};
static const uint8_t uid[] = {0x42u, 1u, 2u, 3u};
static const uint8_t command[] = {1u, 2u};
static const uint8_t ndef[] = {3u, 4u, 5u};
static const h2_pal_nfc_data_read_t* reservation;
static h2_pal_result_t exchange_result, finish_result;
static unsigned prepares, exchanges, finishes, ndef_commits, direct_writes;
static unsigned bus_calls, init_calls, deinit_calls, scans, reads, writes;
static h2_pal_result_t init_result = H2_PAL_OK;
static int bus_storage, device_storage;
static unsigned sequence_writes, fail_write;
i2c_master_bus_handle_t h2_esp_zero_esp_board_i2c_bus(void) {
  ++bus_calls;
  return (i2c_master_bus_handle_t)&bus_storage;
}
const h2_pal_periph_api_t* h2_esp_board_periph_api(void) { return NULL; }
const h2_pal_log_api_t* h2_esp_board_log_api(void) {
  static const h2_pal_log_api_t log = {0};
  return &log;
}

const h2_pal_time_api_t* h2_esp_board_time_api(void) {
  static const h2_pal_time_api_t time = {0};
  return &time;
}

h2_pal_result_t h2_esp_nfc_fm175xx_init(
    h2_esp_nfc_fm175xx_t* adapter, const h2_esp_nfc_fm175xx_config_t* config) {
  (void)adapter;
  assert(config->id == reader_id);
  assert(config->bus == (i2c_master_bus_handle_t)&bus_storage);
  assert(config->i2c_address == 0x28u);
  assert(config->i2c_speed_hz == H2_ZERO_ESP_PERIPHERAL_I2C_SPEED_HZ);
  assert(config->log == h2_esp_board_log_api());
  assert(config->time == h2_esp_board_time_api());
  assert(config->read_capacity == 512u);
  ++init_calls;
  return init_result;
}
static h2_pal_result_t scan(void* user, h2_pal_periph_id_t id,
                            h2_pal_nfc_scan_t* out) {
  (void)user;
  (void)id;
  (void)out;
  ++scans;
  return reservation == NULL ? H2_PAL_OK : H2_PAL_ERR_BUSY;
}
static h2_pal_result_t read_card(void* user, h2_pal_periph_id_t id,
                                 const uint8_t* uid, uint8_t uid_len,
                                 h2_pal_nfc_data_type_t type,
                                 const h2_pal_mem_api_t* mem,
                                 h2_pal_nfc_data_read_t* out) {
  (void)user;
  (void)id;
  (void)uid;
  (void)uid_len;
  (void)type;
  (void)mem;
  (void)out;
  ++reads;
  return reservation == NULL ? H2_PAL_OK : H2_PAL_ERR_BUSY;
}

static h2_pal_result_t write_card(void* user, h2_pal_periph_id_t id,
                                  const uint8_t* expected_uid, uint8_t uid_len,
                                  h2_pal_nfc_data_type_t type,
                                  const uint8_t* bytes, size_t length) {
  (void)user;
  assert(id == reader_id && expected_uid == uid && uid_len == sizeof(uid));
  assert(type == H2_PAL_NFC_DATA_NDEF && bytes == ndef &&
         length == sizeof(ndef));
  ++direct_writes;
  h2_pal_nfc_scan_t scan_result;
  assert(h2_pal_nfc_scan_nfc_reader(h2_esp_board_nfc_api(), id, &scan_result) ==
         H2_PAL_ERR_BUSY);
  return reservation == NULL ? H2_PAL_OK : H2_PAL_ERR_BUSY;
}

static h2_pal_result_t prepare_card(void* user, h2_pal_periph_id_t id,
                                    const uint8_t* expected_uid,
                                    uint8_t uid_len,
                                    const h2_pal_mem_api_t* mem,
                                    h2_pal_nfc_data_read_t* out) {
  (void)user;
  assert(id == reader_id && expected_uid == uid && uid_len == sizeof(uid));
  assert(mem == &allocator && out != NULL);
  ++prepares;
  if (reservation != NULL) return H2_PAL_ERR_BUSY;
  reservation = out;
  return H2_PAL_OK;
}

static h2_pal_result_t finish_card(void* user, h2_pal_periph_id_t id,
                                   const h2_pal_nfc_data_read_t* prepared,
                                   const uint8_t* bytes, size_t length) {
  (void)user;
  assert(id == reader_id);
  if (prepared != reservation) return H2_PAL_ERR_INVALID_STATE;
  assert((bytes == NULL && length == 0u) ||
         (bytes == ndef && length == sizeof(ndef)));
  h2_pal_nfc_scan_t scan_result;
  assert(h2_pal_nfc_scan_nfc_reader(h2_esp_board_nfc_api(), id, &scan_result) ==
         H2_PAL_ERR_BUSY);
  ++finishes;
  if (bytes != NULL) ++ndef_commits;
  reservation = NULL;
  return finish_result;
}

static h2_pal_result_t select_card(void* user, const uint8_t* selected_uid,
                                   uint8_t uid_length, const uint8_t header[16],
                                   h2_pal_nfc_reader_options_t* options) {
  assert(selected_uid == uid && uid_length == sizeof(uid));
  assert(header[0] == uid[0]);
  h2_pal_nfc_scan_t scan_result;
  h2_pal_nfc_data_read_t data;
  const h2_pal_nfc_api_t* nfc = h2_esp_board_nfc_api();
  const unsigned before_scans = scans, before_reads = reads;
  assert(h2_pal_nfc_scan_nfc_reader(nfc, reader_id, &scan_result) ==
         H2_PAL_ERR_BUSY);
  assert(h2_pal_nfc_read_nfc_data(nfc, reader_id, uid, sizeof(uid),
                                  H2_PAL_NFC_DATA_NDEF, &allocator,
                                  &data) == H2_PAL_ERR_BUSY);
  assert(scans == before_scans && reads == before_reads);
  options->prepare_ndef_write = true;
  return *(const h2_pal_result_t*)user;
}

static h2_pal_result_t prepare_session(
    void* user, h2_pal_periph_id_t id, const uint8_t* expected_uid,
    uint8_t uid_len, h2_pal_nfc_reader_select_fn select, void* select_user,
    const h2_pal_mem_api_t* mem, h2_pal_nfc_data_read_t* out) {
  assert(user != NULL && select == select_card);
  assert(id == reader_id && expected_uid == uid && uid_len == sizeof(uid));
  const uint8_t header[16] = {uid[0]};
  h2_pal_nfc_reader_options_t options = {0};
  h2_pal_result_t rc =
      select(select_user, expected_uid, uid_len, header, &options);
  assert(options.prepare_ndef_write);
  if (rc != H2_PAL_OK) return rc;
  return prepare_card(user, id, expected_uid, uid_len, mem, out);
}

static h2_pal_result_t exchange_session(void* user, h2_pal_periph_id_t id,
                                        const h2_pal_nfc_data_read_t* prepared,
                                        const uint8_t* bytes, size_t length,
                                        uint32_t timeout_ms, uint8_t* reply,
                                        size_t capacity,
                                        h2_pal_nfc_reader_reply_t* result) {
  assert(user != NULL && id == reader_id);
  if (prepared != reservation) return H2_PAL_ERR_INVALID_STATE;
  assert(bytes == command && length == sizeof(command));
  assert(timeout_ms == 19u && capacity == 1u);
  assert(h2_pal_nfc_finish_ndef_write(h2_esp_board_nfc_api(), id, prepared,
                                      NULL, 0u) == H2_PAL_ERR_BUSY);
  ++exchanges;
  if (exchange_result != H2_PAL_OK) return exchange_result;
  reply[0] = 0x37u;
  *result = (h2_pal_nfc_reader_reply_t){.bits = 8u, .crc_valid = true};
  return H2_PAL_OK;
}

const h2_pal_nfc_reader_session_api_t* h2_esp_nfc_fm175xx_session_api(
    h2_esp_nfc_fm175xx_t* adapter) {
  static h2_pal_nfc_reader_session_api_t api = {
      .prepare = prepare_session,
      .exchange = exchange_session,
  };
  assert(adapter != NULL);
  api.user = adapter;
  return &api;
}

const h2_pal_nfc_api_t* h2_esp_nfc_fm175xx_api(h2_esp_nfc_fm175xx_t* adapter) {
  (void)adapter;
  static const h2_pal_nfc_vtable_t vtable = {
      .scan_nfc_reader = scan,
      .read_nfc_data = read_card,
      .write_nfc_data = write_card,
      .prepare_ndef_write = prepare_card,
      .finish_ndef_write = finish_card,
  };
  static const h2_pal_nfc_api_t api = {.vtable = &vtable};
  return &api;
}
void h2_esp_nfc_fm175xx_deinit(h2_esp_nfc_fm175xx_t* adapter) {
  (void)adapter;
  reservation = NULL;
  ++deinit_calls;
}
esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus,
                                    const i2c_device_config_t* config,
                                    i2c_master_dev_handle_t* device) {
  assert(bus == (i2c_master_bus_handle_t)&bus_storage);
  assert(config->device_address == 0x28u);
  sequence_writes = 0;
  *device = (i2c_master_dev_handle_t)&device_storage;
  return ESP_OK;
}
esp_err_t i2c_master_transmit(i2c_master_dev_handle_t device,
                              const uint8_t* data, size_t size,
                              int timeout_ms) {
  static const uint8_t expected[][2] = {{1, 0x20}, {0x14, 0x80}, {1, 0x30}};
  assert(device == (i2c_master_dev_handle_t)&device_storage);
  assert(size == 2u && timeout_ms == 20);
  assert(data[0] == expected[sequence_writes % 3u][0]);
  assert(data[1] == expected[sequence_writes % 3u][1]);
  ++writes;
  ++sequence_writes;
  return sequence_writes == fail_write ? ESP_ERR_INVALID_STATE : ESP_OK;
}
esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t device) {
  assert(device == (i2c_master_dev_handle_t)&device_storage);
  return ESP_OK;
}
static void test_scan_power_policy(void) {
  const h2_pal_nfc_api_t* nfc = h2_esp_board_nfc_api();
  h2_pal_nfc_scan_t result = {0};
  h2_pal_nfc_data_read_t data = {0};
  const h2_pal_mem_api_t mem = {0};
  const h2_pal_periph_id_t id = H2_ZERO_ESP_NFC_READER_ID;
  assert(!h2_esp_board_nfc_enabled());
  assert(nfc->vtable->scan_nfc_reader(NULL, id, &result) ==
         H2_PAL_ERR_UNSUPPORTED);
  assert(nfc->vtable->read_nfc_data(NULL, id, NULL, 0, 0, &mem, &data) ==
         H2_PAL_ERR_UNSUPPORTED);
  assert(init_calls == 0 && bus_calls == 0);
  h2_esp_board_set_nfc_enabled(true); /* MFG's explicit startup path. */
  assert(init_calls == 0 && writes == 0);
  assert(nfc->vtable->read_nfc_data(NULL, id, NULL, 0, 0, &mem, &data) ==
         H2_PAL_ERR_UNSUPPORTED);
  assert(init_calls == 0);
  assert(nfc->vtable->scan_nfc_reader(NULL, id, &result) == H2_PAL_OK);
  assert(init_calls == 1 && scans == 1);
  assert(nfc->vtable->read_nfc_data(NULL, id, NULL, 0, 0, &mem, &data) ==
         H2_PAL_OK);
  assert(reads == 1);
  h2_esp_board_set_nfc_enabled(false);
  assert(writes == 0 && deinit_calls == 0);
  assert(nfc->vtable->read_nfc_data(NULL, id, NULL, 0, 0, &mem, &data) ==
         H2_PAL_ERR_UNSUPPORTED);
  assert(nfc->vtable->scan_nfc_reader(NULL, id, &result) ==
         H2_PAL_ERR_UNSUPPORTED);
  assert(writes == 3 && deinit_calls == 1);
  assert(nfc->vtable->scan_nfc_reader(NULL, id, &result) ==
         H2_PAL_ERR_UNSUPPORTED);
  assert(writes == 3);
  h2_esp_board_set_nfc_enabled(true);
  init_result = H2_PAL_ERR_IO;
  assert(nfc->vtable->scan_nfc_reader(NULL, id, &result) == H2_PAL_ERR_IO);
  init_result = H2_PAL_OK;
  assert(nfc->vtable->scan_nfc_reader(NULL, id, &result) == H2_PAL_OK);
  assert(init_calls == 3);
  for (unsigned failed = 1; failed <= 3; ++failed) {
    h2_esp_board_set_nfc_enabled(true);
    assert(nfc->vtable->scan_nfc_reader(NULL, id, &result) == H2_PAL_OK);
    unsigned before_deinit = deinit_calls;
    h2_esp_board_set_nfc_enabled(false);
    fail_write = failed;
    assert(nfc->vtable->scan_nfc_reader(NULL, id, &result) == H2_PAL_ERR_IO);
    assert(deinit_calls == before_deinit + 1u);
    unsigned before_writes = writes;
    fail_write = 0;
    assert(nfc->vtable->scan_nfc_reader(NULL, id, &result) ==
           H2_PAL_ERR_UNSUPPORTED);
    assert(writes == before_writes + 3u && deinit_calls == before_deinit + 1u);
    before_writes = writes;
    assert(nfc->vtable->scan_nfc_reader(NULL, id, &result) ==
           H2_PAL_ERR_UNSUPPORTED);
    assert(writes == before_writes);
  }
  /* Re-enabling cannot overwrite an incompletely powered-down reader. */
  h2_esp_board_set_nfc_enabled(true);
  assert(nfc->vtable->scan_nfc_reader(NULL, id, &result) == H2_PAL_OK);
  unsigned before_init = init_calls;
  h2_esp_board_set_nfc_enabled(false);
  fail_write = 2;
  assert(nfc->vtable->scan_nfc_reader(NULL, id, &result) == H2_PAL_ERR_IO);
  h2_esp_board_set_nfc_enabled(true);
  assert(nfc->vtable->scan_nfc_reader(NULL, id, &result) == H2_PAL_ERR_IO);
  assert(init_calls == before_init);
  fail_write = 0;
  assert(nfc->vtable->scan_nfc_reader(NULL, id, &result) == H2_PAL_OK);
  assert(init_calls == before_init + 1u);
  h2_esp_board_set_nfc_enabled(false);
  assert(h2_pal_nfc_scan_nfc_reader(nfc, id, &result) ==
         H2_PAL_ERR_UNSUPPORTED);
}

static void test_reader_session(void) {
  const h2_pal_nfc_api_t* nfc = h2_esp_board_nfc_api();
  const h2_pal_nfc_reader_session_api_t* session =
      h2_esp_board_nfc_session_api();
  h2_pal_nfc_data_read_t data = {0}, stale = {0};
  h2_pal_nfc_scan_t scan_result;
  h2_pal_nfc_reader_reply_t result = {0};
  uint8_t reply[1];
  h2_pal_result_t select_result = H2_PAL_ERR_IO;
  assert(session != NULL && session->prepare != NULL &&
         session->exchange != NULL);
  const unsigned before_init = init_calls;
  assert(session->prepare(session->user, reader_id, uid, sizeof(uid),
                          select_card, &select_result, &allocator,
                          &data) == H2_PAL_ERR_UNSUPPORTED);
  assert(init_calls == before_init);
  h2_esp_board_set_nfc_enabled(true);
  assert(session->prepare(session->user, reader_id + 1u, uid, sizeof(uid),
                          select_card, &select_result, &allocator,
                          &data) == H2_PAL_ERR_NOT_FOUND);
  assert(session->exchange(session->user, reader_id, &data, command,
                           sizeof(command), 19u, reply, sizeof(reply),
                           &result) == H2_PAL_ERR_INVALID_STATE);
  assert(init_calls == before_init);

  /* Session prepare can initialize the reader without an initial scan. */
  assert(session->prepare(session->user, reader_id, uid, sizeof(uid),
                          select_card, &select_result, &allocator,
                          &data) == H2_PAL_ERR_IO);
  assert(init_calls == before_init + 1u && prepares == 0u);
  select_result = H2_PAL_OK;
  assert(session->prepare(session->user, reader_id, uid, sizeof(uid),
                          select_card, &select_result, &allocator,
                          &data) == H2_PAL_OK);
  assert(init_calls == before_init + 1u && prepares == 1u);
  assert(h2_pal_nfc_scan_nfc_reader(nfc, reader_id, &scan_result) ==
         H2_PAL_ERR_BUSY);
  assert(h2_pal_nfc_read_nfc_data(nfc, reader_id, uid, sizeof(uid),
                                  H2_PAL_NFC_DATA_NDEF, &allocator,
                                  &stale) == H2_PAL_ERR_BUSY);
  assert(session->exchange(session->user, reader_id, &stale, command,
                           sizeof(command), 19u, reply, sizeof(reply),
                           &result) == H2_PAL_ERR_INVALID_STATE);
  exchange_result = H2_PAL_ERR_TIMEOUT;
  assert(session->exchange(session->user, reader_id, &data, command,
                           sizeof(command), 19u, reply, sizeof(reply),
                           &result) == H2_PAL_ERR_TIMEOUT);
  assert(exchanges == 1u);
  exchange_result = H2_PAL_OK;
  assert(session->exchange(session->user, reader_id, &data, command,
                           sizeof(command), 19u, reply, sizeof(reply),
                           &result) == H2_PAL_OK);
  assert(exchanges == 2u && reply[0] == 0x37u && result.bits == 8u &&
         result.crc_valid);
  assert(h2_pal_nfc_finish_ndef_write(nfc, reader_id, &data, NULL, 0u) ==
         H2_PAL_OK);
  assert(finishes == 1u);
  assert(h2_pal_nfc_scan_nfc_reader(nfc, reader_id, &scan_result) == H2_PAL_OK);

  assert(session->prepare(session->user, reader_id, uid, sizeof(uid),
                          select_card, &select_result, &allocator,
                          &data) == H2_PAL_OK);
  finish_result = H2_PAL_ERR_IO;
  assert(h2_pal_nfc_finish_ndef_write(nfc, reader_id, &data, ndef,
                                      sizeof(ndef)) == H2_PAL_ERR_IO);
  assert(finishes == 2u);
  assert(h2_pal_nfc_finish_ndef_write(nfc, reader_id, &data, NULL, 0u) ==
         H2_PAL_ERR_INVALID_STATE);
  finish_result = H2_PAL_OK;
  assert(h2_pal_nfc_prepare_ndef_write(nfc, reader_id, uid, sizeof(uid),
                                       &allocator, &data) == H2_PAL_OK);
  assert(h2_pal_nfc_finish_ndef_write(nfc, reader_id, &data, ndef,
                                      sizeof(ndef)) == H2_PAL_OK);
  assert(h2_pal_nfc_write_nfc_data(nfc, reader_id, uid, sizeof(uid),
                                   H2_PAL_NFC_DATA_NDEF, ndef,
                                   sizeof(ndef)) == H2_PAL_OK);
  assert(prepares == 3u && finishes == 3u && direct_writes == 1u);

  assert(session->prepare(session->user, reader_id, uid, sizeof(uid),
                          select_card, &select_result, &allocator,
                          &data) == H2_PAL_OK);
  const unsigned before_deinit = deinit_calls;
  h2_esp_board_set_nfc_enabled(false);
  assert(session->exchange(session->user, reader_id, &data, command,
                           sizeof(command), 19u, reply, sizeof(reply),
                           &result) == H2_PAL_ERR_UNSUPPORTED);
  assert(h2_pal_nfc_write_nfc_data(nfc, reader_id, uid, sizeof(uid),
                                   H2_PAL_NFC_DATA_NDEF, ndef,
                                   sizeof(ndef)) == H2_PAL_ERR_UNSUPPORTED);
  assert(deinit_calls == before_deinit);
  assert(h2_pal_nfc_scan_nfc_reader(nfc, reader_id, &scan_result) ==
         H2_PAL_ERR_UNSUPPORTED);
  assert(deinit_calls == before_deinit + 1u && direct_writes == 1u);
  h2_esp_board_set_nfc_enabled(true);
  assert(h2_pal_nfc_scan_nfc_reader(nfc, reader_id, &scan_result) == H2_PAL_OK);
  assert(session->exchange(session->user, reader_id, &data, command,
                           sizeof(command), 19u, reply, sizeof(reply),
                           &result) == H2_PAL_ERR_INVALID_STATE);
  assert(exchanges == 2u);
  h2_esp_board_set_nfc_enabled(false);
  assert(h2_pal_nfc_scan_nfc_reader(nfc, reader_id, &scan_result) ==
         H2_PAL_ERR_UNSUPPORTED);
}

static void test_finish_after_disabling(bool write) {
  const h2_pal_nfc_api_t* nfc = h2_esp_board_nfc_api();
  const h2_pal_nfc_reader_session_api_t* session =
      h2_esp_board_nfc_session_api();
  h2_pal_nfc_data_read_t data = {0};
  h2_pal_nfc_scan_t scan_result = {0};
  h2_pal_result_t select_result = H2_PAL_OK;
  const unsigned before_finishes = finishes, before_commits = ndef_commits;
  const unsigned before_deinit = deinit_calls;
  h2_esp_board_set_nfc_enabled(true);
  assert(session->prepare(session->user, reader_id, uid, sizeof(uid),
                          select_card, &select_result, &allocator,
                          &data) == H2_PAL_OK);

  h2_esp_board_set_nfc_enabled(false);
  assert(h2_pal_nfc_finish_ndef_write(nfc, reader_id, &data,
                                      write ? ndef : NULL,
                                      write ? sizeof(ndef) : 0u) ==
         (write ? H2_PAL_ERR_UNSUPPORTED : H2_PAL_OK));
  assert(finishes == before_finishes + 1u && ndef_commits == before_commits);
  assert(deinit_calls == before_deinit);

  /* A disabled scan would discard the reservation and hide a missed finish. */
  h2_esp_board_set_nfc_enabled(true);
  assert(h2_pal_nfc_scan_nfc_reader(nfc, reader_id, &scan_result) == H2_PAL_OK);
  assert(h2_pal_nfc_finish_ndef_write(nfc, reader_id, &data, NULL, 0u) ==
         H2_PAL_ERR_INVALID_STATE);
  assert(deinit_calls == before_deinit);
  h2_esp_board_set_nfc_enabled(false);
  assert(h2_pal_nfc_scan_nfc_reader(nfc, reader_id, &scan_result) ==
         H2_PAL_ERR_UNSUPPORTED);
}

int main(void) {
  test_scan_power_policy();
  test_reader_session();
  test_finish_after_disabling(false);
  test_finish_after_disabling(true);
  return 0;
}
