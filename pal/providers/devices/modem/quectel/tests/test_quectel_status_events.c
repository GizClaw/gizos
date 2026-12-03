#include "h2_quectel_modem.h"

#include <assert.h>
#include <stdbool.h>
#include <string.h>

_Static_assert(
    sizeof(((h2_quectel_modem_t*)0)->maintenance_response.lines) ==
        H2_QUECTEL_RESPONSE_MAX * H2_QUECTEL_LINE_MAX,
    "Idle maintenance response storage must belong to the provider instance");

static unsigned registration_events;
static unsigned packet_events;
static unsigned signal_events;
static unsigned call_events;
static unsigned sim_absent_events;
static unsigned sim_ready_events;
static unsigned ended_events;
static unsigned changed_events;
static h2_pal_modem_call_status_t last_call;

static int post(void* user, const h2_pal_system_event_t* event,
                uint32_t timeout_ms) {
  (void)user;
  assert(timeout_ms == 0u);
  switch (event->type) {
    case H2_PAL_SYSTEM_EVENT_TYPE_MODEM_REGISTRATION_CHANGED:
      registration_events++;
      break;
    case H2_PAL_SYSTEM_EVENT_TYPE_MODEM_PACKET_CHANGED:
      packet_events++;
      break;
    case H2_PAL_SYSTEM_EVENT_TYPE_MODEM_SIGNAL_CHANGED:
      signal_events++;
      break;
    case H2_PAL_SYSTEM_EVENT_TYPE_MODEM_CALL_INCOMING:
    case H2_PAL_SYSTEM_EVENT_TYPE_MODEM_CALL_ENDED:
    case H2_PAL_SYSTEM_EVENT_TYPE_MODEM_CALL_STATE_CHANGED:
      last_call = ((const h2_pal_modem_call_event_t*)event->payload)->call;
      if (event->type == H2_PAL_SYSTEM_EVENT_TYPE_MODEM_CALL_INCOMING) {
        call_events++;
      }
      if (event->type == H2_PAL_SYSTEM_EVENT_TYPE_MODEM_CALL_ENDED) {
        ended_events++;
      }
      if (event->type == H2_PAL_SYSTEM_EVENT_TYPE_MODEM_CALL_STATE_CHANGED) {
        changed_events++;
      }
      break;
    case H2_PAL_SYSTEM_EVENT_TYPE_MODEM_SIM_CHANGED: {
      assert(event->payload_size == sizeof(h2_pal_modem_status_t));
      const h2_pal_modem_status_t* status = event->payload;
      if (status->sim == H2_PAL_MODEM_SIM_STATE_ABSENT) {
        sim_absent_events++;
      }
      if (status->sim == H2_PAL_MODEM_SIM_STATE_READY) {
        sim_ready_events++;
      }
      break;
    }
    default:
      break;
  }
  return H2_PAL_OK;
}

static h2_pal_result_t command(void* user, const char* cmd, char* response,
                               size_t response_size, uint32_t timeout_ms) {
  (void)user;
  (void)timeout_ms;
  const char* text = "OK\r\n";
  if (strcmp(cmd, "AT+CPIN?") == 0) {
    text = "+CPIN: READY\r\nOK\r\n";
  } else if (strcmp(cmd, "AT+CEREG?") == 0) {
    text = "+CEREG: 2,1\r\nOK\r\n";
  } else if (strcmp(cmd, "AT+CGATT?") == 0) {
    text = "+CGATT: 1\r\nOK\r\n";
  } else if (strcmp(cmd, "AT+CSQ") == 0) {
    text = "+CSQ: 20,99\r\nOK\r\n";
  }
  assert(response_size > strlen(text));
  memcpy(response, text, strlen(text) + 1u);
  return H2_PAL_OK;
}

typedef struct cpin_transport {
  h2_quectel_modem_t* modem;
  h2_modem_rx_t receiver;
  const char* line;
  const char* rx_command;
  unsigned calls;
  int ready;
} cpin_transport_t;

static h2_pal_result_t failing_cpin_command(void* user, const char* cmd,
                                            char* response,
                                            size_t response_size,
                                            uint32_t timeout_ms) {
  cpin_transport_t* transport = user;
  if (strcmp(cmd, "AT+CPIN?") == 0) {
    transport->calls++;
    if (transport->ready) {
      return command(NULL, cmd, response, response_size, timeout_ms);
    }
    /* Physical RX sees the terminal line before command() drops its text.
     * No worker is installed: the same poll must consume the RX outcome. */
    if (transport->line != NULL) {
      assert(h2_quectel_rx_feed(transport->modem, &transport->receiver,
                                transport->receiver.next_offset,
                                (const uint8_t*)transport->line,
                                strlen(transport->line),
                                transport->rx_command) == H2_PAL_OK);
    }
    assert(response_size > 0u);
    response[0] = '\0';
    return H2_PAL_ERR_UNAVAILABLE;
  }
  return command(NULL, cmd, response, response_size, timeout_ms);
}

static void test_sim_absent_rx(const h2_pal_system_event_api_t* events) {
  static const char* const absent_lines[] = {
      "+CME ERROR: 10\r\n",
      "+CME ERROR: SIM not inserted\r\n",
  };
  for (size_t i = 0u; i < sizeof(absent_lines) / sizeof(absent_lines[0]); i++) {
    h2_quectel_modem_t modem;
    cpin_transport_t transport = {
        .modem = &modem,
        .line = absent_lines[i],
        .rx_command = "AT+CPIN?",
    };
    const h2_quectel_modem_config_t config = {
        .command = failing_cpin_command,
        .transport_user = &transport,
        .system_events = events,
    };
    assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
    h2_pal_modem_status_t status;
    const unsigned before = sim_absent_events;
    assert(h2_pal_modem_get_status(&modem.platform, &status) == H2_PAL_OK);
    assert(status.sim == H2_PAL_MODEM_SIM_STATE_ABSENT);
    assert(transport.calls == 1u);
    assert(sim_absent_events == before + 1u);
    assert(h2_pal_modem_get_status(&modem.platform, &status) == H2_PAL_OK);
    assert(status.sim == H2_PAL_MODEM_SIM_STATE_ABSENT);
    assert(sim_absent_events == before + 1u);

    transport.ready = 1;
    assert(h2_pal_modem_get_status(&modem.platform, &status) == H2_PAL_OK);
    assert(status.sim == H2_PAL_MODEM_SIM_STATE_READY);
    /* A later empty failure must not reuse the earlier absence marker. */
    transport.ready = 0;
    transport.line = NULL;
    assert(h2_pal_modem_get_status(&modem.platform, &status) == H2_PAL_OK);
    assert(status.sim == H2_PAL_MODEM_SIM_STATE_UNKNOWN);
    assert(sim_absent_events == before + 1u);

    static const char* const other_commands[] = {"AT+CSQ", NULL,
                                                 "AT+CPIN?extra"};
    for (size_t j = 0u; j < sizeof(other_commands) / sizeof(other_commands[0]);
         j++) {
      transport.ready = 1;
      assert(h2_pal_modem_get_status(&modem.platform, &status) == H2_PAL_OK);
      assert(status.sim == H2_PAL_MODEM_SIM_STATE_READY);
      assert(h2_quectel_rx_feed(
                 &modem, &transport.receiver, transport.receiver.next_offset,
                 (const uint8_t*)absent_lines[i], strlen(absent_lines[i]),
                 other_commands[j]) == H2_PAL_OK);
      assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_READY);
      transport.ready = 0;
      transport.line = absent_lines[i];
      transport.rx_command = other_commands[j];
      assert(h2_pal_modem_get_status(&modem.platform, &status) == H2_PAL_OK);
      assert(status.sim == H2_PAL_MODEM_SIM_STATE_UNKNOWN);
      assert(sim_absent_events == before + 1u);
    }
    transport.line = "+CME ERROR: 100\r\n";
    transport.rx_command = "AT+CPIN?";
    assert(h2_pal_modem_get_status(&modem.platform, &status) == H2_PAL_OK);
    assert(status.sim == H2_PAL_MODEM_SIM_STATE_UNKNOWN);
    assert(sim_absent_events == before + 1u);
    assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
  }
}

/* Exercise the same deferred entry installed on the URC worker
 * deterministically. */
void h2_quectel_sim_recover(void* user);
typedef struct recovery_transport {
  h2_quectel_modem_t* modem;
  const char* cpin;
  unsigned queries;
  unsigned imsi;
  int remove_during_query;
} recovery_transport_t;

static h2_pal_result_t recovery_command(void* user, const char* cmd,
                                        char* response, size_t size,
                                        uint32_t timeout_ms) {
  recovery_transport_t* transport = user;
  if (strcmp(cmd, "AT+CPIN?") == 0) {
    transport->queries++;
    if (transport->remove_during_query) {
      h2_quectel_handle_urc_line(transport->modem, "+QSIMSTAT: 1,0");
    }
    assert(size > strlen(transport->cpin));
    strcpy(response, transport->cpin);
    return H2_PAL_OK;
  }
  if (strcmp(cmd, "AT+CIMI") == 0) {
    transport->imsi++;
  }
  return command(NULL, cmd, response, size, timeout_ms);
}

static void test_insertion_recovery(const h2_pal_system_event_api_t* events) {
  h2_quectel_modem_t modem;
  recovery_transport_t transport = {.modem = &modem};
  const h2_quectel_modem_config_t config = {
      .command = recovery_command,
      .transport_user = &transport,
      .system_events = events,
  };
  assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
  modem.opened = 1u;
  for (unsigned cycle = 0u; cycle < 6u; cycle++) {
    h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,0");
    assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_ABSENT);
    unsigned before = transport.queries;
    h2_quectel_sim_recover(&modem);
    h2_quectel_handle_urc_line(&modem, "+CPIN: READY");
    assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_ABSENT);
    assert(modem.sim_query_pending);
    h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,0");
    assert(transport.queries == before);
    h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,1");
    assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_UNKNOWN);
    assert(transport.queries == before); /* Callback performs no AT I/O. */
    transport.cpin = "+CPIN: NOT READY\r\nOK\r\n";
    h2_quectel_sim_recover(&modem);
    assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_UNKNOWN);
    if (cycle % 3u == 0u) {
      transport.cpin = "+CPIN: READY\r\nOK\r\n";
      h2_quectel_sim_recover(&modem);
    } else if (cycle % 3u == 1u) {
      h2_quectel_handle_urc_line(&modem, "+CPIN: READY");
    } else {
      transport.cpin = "+CPIN: SIM PIN\r\nOK\r\n";
      h2_quectel_sim_recover(&modem);
      assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_LOCKED);
      assert(modem.sim_poll_remaining == 0u);
      continue;
    }
    assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_READY);
    unsigned imsi_before = transport.imsi;
    for (unsigned tick = 0u; tick < 4u; tick++) {
      h2_quectel_sim_recover(&modem);
    }
    assert(transport.imsi == imsi_before + 1u);
    assert(modem.observed_status.registration ==
           H2_PAL_MODEM_REGISTRATION_HOME);
    assert(modem.observed_status.packet == H2_PAL_MODEM_PACKET_ATTACHED);
    assert(modem.sim_poll_remaining == 0u);
  }
  h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,0");
  h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,1");
  transport.cpin = "+CPIN: NOT READY\r\nOK\r\n";
  unsigned before = transport.queries;
  for (unsigned tick = 0u; tick < 40u; tick++) {
    h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,1");
    h2_quectel_sim_recover(&modem);
  }
  assert(transport.queries == before + 30u);
  assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_UNKNOWN);
  h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,0");
  h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,1");
  transport.cpin = "+CPIN: READY\r\nOK\r\n";
  transport.remove_during_query = 1;
  h2_quectel_sim_recover(&modem);
  assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_ABSENT);
  assert(modem.sim_poll_remaining == 0u);
  modem.opened = 0u;
  assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
}

static void test_missing_insertion(const h2_pal_system_event_api_t* events) {
  h2_quectel_modem_t modem;
  recovery_transport_t t = {.modem = &modem};
  const h2_quectel_modem_config_t config = {
      .command = recovery_command,
      .transport_user = &t,
      .system_events = events,
  };
  assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
  modem.opened = 1u;
  const char* negative[] = {"+CPIN: NOT INSERTED\r\nOK\r\n", "ERROR\r\n",
                            "+CME ERROR: SIM not inserted\r\n"};
  for (unsigned cycle = 0; cycle < 6u; cycle++) {
    h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,0");
    unsigned ready = sim_ready_events, before = t.queries;
    t.cpin = negative[cycle % 3u];
    for (unsigned tick = 0; tick < 15u; tick++) h2_quectel_sim_recover(&modem);
    assert(t.queries == before + 3u);
    assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_ABSENT);
    assert(sim_ready_events == ready);
    t.cpin = "+CPIN: READY\r\nOK\r\n";
    if (cycle % 2u) {
      h2_quectel_handle_urc_line(&modem, "+CPIN: READY");
      assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_ABSENT &&
             sim_ready_events == ready);
      assert(t.queries == before + 3u);
      h2_quectel_sim_recover(&modem);
    } else {
      for (unsigned tick = 0; tick < 5u; tick++) h2_quectel_sim_recover(&modem);
    }
    assert(modem.sim_presence == 1u &&
           modem.sim_state == H2_PAL_MODEM_SIM_STATE_READY);
    assert(sim_ready_events == ready + 1u);
    unsigned imsi = t.imsi;
    for (unsigned tick = 0; tick < 3u; tick++) h2_quectel_sim_recover(&modem);
    assert(t.imsi == imsi + 1u);
    assert(modem.observed_status.registration ==
           H2_PAL_MODEM_REGISTRATION_HOME);
  }
  h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,0");
  t.cpin = "ERROR\r\n";
  unsigned before = t.queries;
  const char* hints[] = {"+QIND: SMS DONE", "+QIND: PB DONE", "Call Ready"};
  for (unsigned i = 0; i < 3u; i++) {
    h2_quectel_handle_urc_line(&modem, hints[i]);
    assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_ABSENT);
    h2_quectel_sim_recover(&modem);
  }
  assert(t.queries == before + 1u);
  /* Removal interleaved in the command text must invalidate later CPIN
   * lines from that same exchange, even during SIM-independent prepare. */
  h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,1");
  modem.preparing = 1u;
  t.cpin = "+QSIMSTAT: 1,0\r\n+CPIN: READY\r\nOK\r\n";
  unsigned ready = sim_ready_events;
  h2_quectel_sim_recover(&modem);
  assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_ABSENT &&
         sim_ready_events == ready);
  modem.preparing = 0u;
  h2_quectel_handle_urc_line(&modem, "+CPIN: READY");
  t.cpin = "ERROR\r\n";
  h2_quectel_sim_recover(&modem);
  assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_ABSENT &&
         sim_ready_events == ready);
  assert(h2_quectel_modem_transport_closed(&modem) == H2_PAL_OK);
  before = t.queries;
  for (unsigned tick = 0; tick < 20u; tick++) h2_quectel_sim_recover(&modem);
  assert(t.queries == before);
  assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
}

typedef struct call_transport {
  h2_quectel_modem_t* modem;
  const char* during_command;
  const char* reply;
} call_transport_t;

static h2_pal_result_t call_command(void* user, const char* cmd, char* response,
                                    size_t size, uint32_t timeout_ms) {
  call_transport_t* transport = user;
  if (transport->during_command != NULL) {
    h2_quectel_handle_urc_line(transport->modem, transport->during_command);
  }
  if (strcmp(cmd, "AT+CLCC") == 0) {
    const char* text = transport->reply != NULL
                           ? transport->reply
                           : "+CLCC: 1,1,0,0,0,\"123\",129\r\nOK\r\n";
    assert(size > strlen(text));
    strcpy(response, text);
    return H2_PAL_OK;
  }
  return command(NULL, cmd, response, size, timeout_ms);
}

static void test_polled_voice_call_list(
    const h2_pal_system_event_api_t* events) {
  static const struct {
    const char* before;
    const char* reply;
    h2_pal_result_t result;
    h2_pal_modem_call_state_t state;
    const char* number;
    bool new_occurrence;
  } cases[] = {
      {NULL,
       "+CLCC: 1,0,0,1,0,\"\",128\r\n"
       "+CLCC: 7,1,4,0,0,\"13800138000\",129\r\nOK\r\n",
       H2_PAL_OK, H2_PAL_MODEM_CALL_STATE_INCOMING, "13800138000", false},
      {NULL,
       "+CLCC: 7,1,4,0,0,\"13800138000\",129\r\n"
       "+CLCC: 1,0,0,1,0,\"\",128\r\nOK\r\n",
       H2_PAL_OK, H2_PAL_MODEM_CALL_STATE_INCOMING, "13800138000", false},
      {NULL,
       "+CLCC: 1,0,0,1,0,\"\",128\r\n"
       "+CLCC: 3,0,3,0,0,\"10086\",129\r\nOK\r\n",
       H2_PAL_OK, H2_PAL_MODEM_CALL_STATE_ALERTING, "10086", false},
      {NULL,
       "+CLCC: 1,0,0,2,0,\"123\",129\r\n"
       "+CLCC: 7,1,5,0,0,\"13800138000\",129\r\nOK\r\n",
       H2_PAL_OK, H2_PAL_MODEM_CALL_STATE_WAITING, "13800138000", false},
      {NULL, "+CLCC: 1,0,0,1,0,\"\",128\r\nOK\r\n", H2_PAL_OK,
       H2_PAL_MODEM_CALL_STATE_IDLE, "", false},
      {NULL, "OK\r\n", H2_PAL_OK, H2_PAL_MODEM_CALL_STATE_IDLE, "", false},
      {NULL,
       "+CLCC: 1,0,0,1,0,\"\",128\r\n"
       "+CLCC: 2,0,0,1,0,\"\",128\r\n"
       "+CLCC: 3,0,0,1,0,\"\",128\r\n"
       "+CLCC: 4,0,0,1,0,\"\",128\r\n"
       "+CLCC: 7,1,4,0,0,\"13800138000\",129\r\nOK\r\n",
       H2_PAL_OK, H2_PAL_MODEM_CALL_STATE_INCOMING, "13800138000", false},
      {"+CLIP: \"13800138000\",129", "+CLCC: 7,1,4,0,0,\"\",129\r\nOK\r\n",
       H2_PAL_OK, H2_PAL_MODEM_CALL_STATE_INCOMING, "13800138000", false},
      {"^DSCI: 7,1,4,0,123,129",
       "+CLCC: 8,1,4,0,0,\"456\",129\r\n"
       "+CLCC: 7,1,4,0,0,\"123\",129\r\nOK\r\n",
       H2_PAL_OK, H2_PAL_MODEM_CALL_STATE_INCOMING, "123", false},
      {NULL,
       "+CLCC: 7,1,4,0,0,\"123\",129\r\n"
       "+CLCC: 8,1,4,0,0,\"456\",129\r\nOK\r\n",
       H2_PAL_ERR_FORMAT, H2_PAL_MODEM_CALL_STATE_IDLE, "", false},
      {NULL, "+CLCC: 7,1,4,0,0,\"123\",129\r\n+CLCC: bad\r\nOK\r\n",
       H2_PAL_ERR_FORMAT, H2_PAL_MODEM_CALL_STATE_IDLE, "", false},
      {NULL, "+CLCC: 7,1,4\r\nOK\r\n", H2_PAL_ERR_FORMAT,
       H2_PAL_MODEM_CALL_STATE_IDLE, "", false},
      {"+CLCC: 7,1,4,0,0,\"123\",129",
       "+CLCC: 8,1,5,0,0,\"456\",129\r\n"
       "+CLCC: 7,1,4,0,0,\"123\",129\r\nOK\r\n",
       H2_PAL_OK, H2_PAL_MODEM_CALL_STATE_INCOMING, "123", false},
      {"^DSCI: 3,0,3,0,10086,129",
       "+CLCC: 8,1,5,0,0,\"456\",129\r\n"
       "+CLCC: 3,0,0,0,0,\"10086\",129\r\nOK\r\n",
       H2_PAL_OK, H2_PAL_MODEM_CALL_STATE_ACTIVE, "10086", false},
      {"RING",
       "+CLCC: 3,0,0,0,0,\"10086\",129\r\n"
       "+CLCC: 7,1,4,0,0,\"123\",129\r\nOK\r\n",
       H2_PAL_OK, H2_PAL_MODEM_CALL_STATE_INCOMING, "123", false},
      {"+CLCC: 7,1,4,0,0,\"123\",129", "+CLCC: 8,1,4,0,0,\"456\",129\r\nOK\r\n",
       H2_PAL_OK, H2_PAL_MODEM_CALL_STATE_INCOMING, "456", true},
  };
  for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    h2_quectel_modem_t modem;
    call_transport_t transport = {.modem = &modem, .reply = cases[i].reply};
    const h2_quectel_modem_config_t config = {.command = call_command,
                                              .transport_user = &transport,
                                              .system_events = events};
    assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
    if (cases[i].before != NULL)
      h2_quectel_handle_urc_line(&modem, cases[i].before);
    const uint32_t generation = modem.call_generation;
    const int32_t old_id = modem.incoming_call_id;
    h2_pal_modem_call_status_t status;
    assert(h2_pal_modem_get_call_status(&modem.platform, &status) ==
           cases[i].result);
    if (cases[i].result != H2_PAL_OK) {
      assert(modem.call_generation == generation);
    } else {
      assert(status.state == cases[i].state);
      assert(strcmp(status.number, cases[i].number) == 0);
      if (cases[i].state == H2_PAL_MODEM_CALL_STATE_IDLE)
        assert(modem.call_generation == generation && !modem.call_hold);
      else if (cases[i].state == H2_PAL_MODEM_CALL_STATE_INCOMING ||
               cases[i].state == H2_PAL_MODEM_CALL_STATE_WAITING)
        assert(status.direction == H2_PAL_MODEM_CALL_DIRECTION_INCOMING);
      else
        assert(status.direction == H2_PAL_MODEM_CALL_DIRECTION_OUTGOING);
      if (cases[i].new_occurrence)
        assert(status.call_id != old_id && modem.incoming_modem_call_id == 8);
    }
    assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
  }
}

static void test_polled_voice_disappearance(
    const h2_pal_system_event_api_t* events) {
  const char* absent[] = {"OK\r\n", "+CLCC: 1,0,0,1,0,\"\",128\r\nOK\r\n"};
  for (size_t i = 0u; i < sizeof(absent) / sizeof(absent[0]); ++i) {
    h2_quectel_modem_t modem;
    const char* voice = "+CLCC: 7,1,4,0,0,\"123\",129\r\nOK\r\n";
    call_transport_t transport = {.modem = &modem, .reply = voice};
    const h2_quectel_modem_config_t config = {.command = call_command,
                                              .transport_user = &transport,
                                              .system_events = events};
    assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
    h2_pal_modem_call_status_t status;
    assert(h2_pal_modem_get_call_status(&modem.platform, &status) == H2_PAL_OK);
    const int32_t first_id = status.call_id;
    const unsigned ended = ended_events;
    transport.reply = absent[i];
    assert(h2_pal_modem_get_call_status(&modem.platform, &status) == H2_PAL_OK);
    assert(status.state == H2_PAL_MODEM_CALL_STATE_ENDED &&
           status.call_id == first_id && ended_events == ended + 1u);
    assert(modem.incoming_call_id == 0 && !modem.call_hold);
    assert(h2_pal_modem_get_call_status(&modem.platform, &status) == H2_PAL_OK);
    assert(status.state == H2_PAL_MODEM_CALL_STATE_IDLE &&
           ended_events == ended + 1u);
    h2_quectel_handle_urc_line(&modem, "+CLIP: \"123\",129");
    assert(modem.incoming_call_id == 0);
    /* A reused modem index must establish a fresh application occurrence. */
    transport.reply = voice;
    assert(h2_pal_modem_get_call_status(&modem.platform, &status) == H2_PAL_OK);
    assert(status.state == H2_PAL_MODEM_CALL_STATE_INCOMING &&
           status.call_id != first_id && modem.incoming_modem_call_id == 7);
    assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
  }
}

static void test_dsci_during_command(const h2_pal_system_event_api_t* events) {
  const char* end = "^DSCI: 1,1,6,0,123,129";
  for (unsigned mode = 0u; mode < 3u; mode++) {
    h2_quectel_modem_t modem;
    call_transport_t transport = {.modem = &modem, .during_command = end};
    const h2_quectel_modem_config_t config = {
        .command = call_command,
        .transport_user = &transport,
        .system_events = events,
    };
    assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
    h2_quectel_handle_urc_line(&modem, "^DSCI: 1,1,4,0,123,129");
    const int32_t id = last_call.call_id;
    unsigned ended = ended_events;
    if (mode == 0u) {
      assert(h2_pal_modem_call_answer(&modem.platform, 1000u) == H2_PAL_OK);
    } else if (mode == 1u) {
      assert(h2_pal_modem_call_hangup(&modem.platform, 1000u) == H2_PAL_OK);
    } else {
      h2_pal_modem_call_status_t status;
      assert(h2_pal_modem_get_call_status(&modem.platform, &status) ==
             H2_PAL_OK);
      assert(status.state == H2_PAL_MODEM_CALL_STATE_ENDED &&
             status.call_id == id);
    }
    assert(ended_events == ended + 1u &&
           last_call.state == H2_PAL_MODEM_CALL_STATE_ENDED);
    assert(last_call.call_id == id && !modem.call_hold);
    assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
  }
}

/* Both solicited and idle RX must classify DSCI independently of commands. */
int h2_quectel_is_urc(const char* line, const char* command);

static void test_dsci(const h2_pal_system_event_api_t* events) {
  h2_quectel_modem_t modem;
  const h2_quectel_modem_config_t config = {.command = command,
                                            .system_events = events};
  assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
  unsigned incoming = call_events, ended = ended_events,
           changed = changed_events;
  assert(h2_quectel_is_urc("^DSCI: 1,1,4,0,123,129", "AT^DSCI=1"));
  assert(h2_quectel_is_urc("^DSCI: 1,1,4,0,123,129", "AT+CLCC"));
  assert(h2_quectel_is_urc("^DSCI: 1,1,4,0,123,129", NULL));
  h2_quectel_handle_urc_line(&modem, "^DSCI: 1,1,4,1,123,129");
  h2_quectel_handle_urc_line(&modem, "^DSCI: 1,1,6,1,123,129");
  h2_quectel_handle_urc_line(&modem, "^DSCI: 1,1,4,0");
  assert(call_events == incoming && ended_events == ended && !modem.call_hold);
  h2_quectel_handle_urc_line(&modem, "RING");
  int32_t first = last_call.call_id;
  h2_quectel_handle_urc_line(&modem, "+CLIP: \"123\",129");
  h2_quectel_handle_urc_line(&modem, "^DSCI: 1,1,4,0,123,129");
  assert(last_call.call_id == first && call_events == incoming + 2u);
  h2_quectel_handle_urc_line(&modem, "+CLCC: 1,1,4,0,0,\"123\",129");
  assert(call_events == incoming + 2u);
  h2_quectel_handle_urc_line(&modem, "^DSCI: 1,1,6,0,123,129");
  assert(ended_events == ++ended && last_call.call_id == first &&
         !modem.call_hold);
  h2_quectel_handle_urc_line(&modem, "NO CARRIER");
  h2_quectel_handle_urc_line(&modem, "^DSCI: 1,1,6,0,123,129");
  assert(ended_events == ended);
  h2_quectel_handle_urc_line(&modem, "RING");
  int32_t ringing_id = last_call.call_id;
  h2_quectel_handle_urc_line(&modem, "^DSCI: 1,1,6,0,123,129");
  assert(ended_events == ended && modem.incoming_call_id == ringing_id &&
         modem.call_hold);
  h2_quectel_handle_urc_line(&modem, "NO CARRIER");
  assert(ended_events == ended && modem.incoming_call_id == ringing_id &&
         modem.call_hold);
  h2_quectel_handle_urc_line(&modem, "^DSCI: 2,1,4,0,\"456\",129");
  int32_t second = last_call.call_id;
  assert(second == ringing_id && second != first &&
         strcmp(last_call.number, "456") == 0);
  h2_quectel_handle_urc_line(&modem, "NO CARRIER");
  h2_quectel_handle_urc_line(&modem, "^DSCI: 1,1,6,0,123,129");
  assert(ended_events == ended && modem.incoming_call_id == second &&
         modem.call_hold);
  assert(h2_pal_modem_call_answer(&modem.platform, 1000u) == H2_PAL_OK);
  assert(last_call.state == H2_PAL_MODEM_CALL_STATE_ACTIVE);
  h2_quectel_handle_urc_line(&modem, "^DSCI: 2,1,3,0,456,129");
  h2_quectel_handle_urc_line(&modem, "+CLCC: 2,1,0,0,0,\"456\",129");
  assert(changed_events == changed + 1u);
  assert(h2_pal_modem_call_hangup(&modem.platform, 1000u) == H2_PAL_OK);
  assert(ended_events == ++ended && last_call.call_id == second);
  h2_quectel_handle_urc_line(&modem, "^DSCI: 2,1,6,0,456,129");
  h2_quectel_handle_urc_line(&modem, "NO CARRIER");
  assert(ended_events == ended);
  h2_quectel_handle_urc_line(&modem, "^DSCI: 3,0,2,0,789,129");
  assert(last_call.state == H2_PAL_MODEM_CALL_STATE_DIALING);
  h2_quectel_handle_urc_line(&modem, "^DSCI: 3,0,7,0,789,129");
  assert(last_call.state == H2_PAL_MODEM_CALL_STATE_ALERTING);
  h2_quectel_handle_urc_line(&modem, "^DSCI: 3,0,3,0,789,129");
  assert(last_call.state == H2_PAL_MODEM_CALL_STATE_ACTIVE);
  h2_quectel_handle_urc_line(&modem, "^DSCI: 3,0,6,0,789,129");
  assert(ended_events == ++ended && last_call.call_id == 3);
  h2_quectel_handle_urc_line(&modem, "RDY");
  h2_quectel_handle_urc_line(&modem, "RING");
  h2_quectel_handle_urc_line(&modem, "NO CARRIER");
  assert(ended_events == ++ended);
  h2_quectel_handle_urc_line(&modem, "NO CARRIER");
  assert(ended_events == ended);
  assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
}

void h2_quectel_call_watchdog(void* user);

typedef struct watchdog_transport {
  h2_quectel_modem_t* modem;
  const char* reply;
  const char* urc;
  h2_pal_result_t result;
  unsigned polls;
} watchdog_transport_t;

static h2_pal_result_t watchdog_command(void* user, const char* cmd,
                                        char* response, size_t size,
                                        uint32_t timeout_ms) {
  watchdog_transport_t* t = user;
  if (strcmp(cmd, "AT+CLCC") != 0) {
    return command(NULL, cmd, response, size, timeout_ms);
  }
  assert(timeout_ms == H2_QUECTEL_RING_POLL_TIMEOUT_MS);
  assert(t->modem->operation_depth > 0u);
  assert(response == t->modem->command_response);
  assert(size == sizeof(t->modem->command_response));
  t->polls++;
  if (t->urc != NULL) {
    h2_quectel_handle_urc_line(t->modem, t->urc);
  }
  assert(strlen(t->reply) < size);
  strcpy(response, t->reply);
  return t->result;
}

static h2_pal_result_t watchdog_busy(void* user, h2_pal_mutex_t* mutex) {
  (void)mutex;
  unsigned* attempts = user;
  (*attempts)++;
  return H2_PAL_ERR_BUSY;
}

static void test_nonvoice_clcc_urcs(const h2_pal_system_event_api_t* events) {
  h2_quectel_modem_t modem;
  const h2_quectel_modem_config_t config = {.command = command,
                                            .system_events = events};
  assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
  const char* ignored[] = {
      "+CLCC: 1,0,0,1,0,\"\",128",    "+CLCC: 7,1,4,1,0,\"123\",129",
      "+CLCC: 7,1,4,2,0,\"123\",129", "+CLCC: 7,1,4",
      "+CLCC: 0,1,4,0,0,\"123\",129", "+CLCC: 7,2,4,0,0,\"123\",129",
      "+CLCC: 7,1,6,0,0,\"123\",129"};
  for (unsigned phase = 0u; phase < 2u; ++phase) {
    if (phase == 1u)
      h2_quectel_handle_urc_line(&modem, "+CLCC: 7,1,4,0,0,\"123\",129");
    const uint32_t generation = modem.call_generation;
    const int32_t id = modem.incoming_call_id;
    const unsigned incoming = call_events, changed = changed_events;
    for (size_t i = 0u; i < sizeof(ignored) / sizeof(ignored[0]); ++i)
      h2_quectel_handle_urc_line(&modem, ignored[i]);
    assert(modem.call_generation == generation &&
           modem.incoming_call_id == id && call_events == incoming &&
           changed_events == changed);
    assert(modem.call_hold == phase);
  }
  assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
}

static void test_watchdog_voice_call_list(
    const h2_pal_system_event_api_t* events) {
  const char* replies[] = {
      "+CLCC: 1,0,0,1,0,\"\",128\r\n"
      "+CLCC: 7,1,4,0,0,\"123\",129\r\nOK\r\n",
      "+CLCC: 1,0,0,1,0,\"\",128\r\n"
      "+CLCC: 2,0,0,1,0,\"\",128\r\n"
      "+CLCC: 3,0,0,1,0,\"\",128\r\n"
      "+CLCC: 4,0,0,1,0,\"\",128\r\n"
      "+CLCC: 7,1,4,0,0,\"123\",129\r\nOK\r\n",
      "+CLCC: 7,1,4,1,0,\"123\",129\r\nOK\r\n",
  };
  for (size_t i = 0u; i < sizeof(replies) / sizeof(replies[0]); ++i) {
    h2_quectel_modem_t modem;
    watchdog_transport_t transport = {.modem = &modem, .reply = replies[i]};
    const h2_quectel_modem_config_t config = {.command = watchdog_command,
                                              .transport_user = &transport,
                                              .system_events = events};
    assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
    modem.opened = 1u;
    h2_quectel_handle_urc_line(&modem, "RING");
    const int32_t id = modem.incoming_call_id;
    const unsigned incoming = call_events, ended = ended_events;
    h2_quectel_call_watchdog(&modem);
    assert(transport.polls == 1u && last_call.call_id == id);
    if (i < 2u) {
      assert(call_events == incoming + 1u && ended_events == ended);
      assert(strcmp(last_call.number, "123") == 0);
      assert(modem.incoming_modem_call_id == 7 && modem.call_hold);
    } else {
      assert(call_events == incoming && ended_events == ended + 1u);
      assert(!modem.call_hold);
    }
    modem.opened = 0u;
    assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
  }
}

static void test_ring_watchdog(const h2_pal_system_event_api_t* events) {
  const char* starts[] = {"RING", "+CLIP: \"123\",129",
                          "+CLCC: 7,1,4,0,0,\"123\",129"};
  for (unsigned mode = 0u; mode < 9u; mode++) {
    h2_quectel_modem_t modem;
    watchdog_transport_t t = {.modem = &modem, .reply = "OK\r\n"};
    h2_quectel_modem_config_t config = {
        .command = watchdog_command,
        .transport_user = &t,
        .system_events = events,
    };
    assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
    assert(h2_pal_modem_open(&modem.platform, 1000u) == H2_PAL_OK);
    h2_quectel_handle_urc_line(&modem, starts[mode % 3u]);
    int32_t id = modem.incoming_call_id;
    assert(id != 0);
    unsigned ended = ended_events;
    if (mode == 0u) {
      unsigned attempts = 0u;
      const h2_pal_sync_vtable_t sync_vtable = {.try_lock_mutex =
                                                    watchdog_busy};
      const h2_pal_sync_api_t sync = {.user = &attempts,
                                      .vtable = &sync_vtable};
      modem.config.sync_api = &sync;
      modem.operation_lock = (h2_pal_mutex_t*)&attempts;
      h2_quectel_call_watchdog(&modem);
      assert(attempts == 1u && t.polls == 0u && ended_events == ended);
      modem.operation_lock = NULL;
      modem.config.sync_api = NULL;
      /* One worker idle interval after remote disappearance. */
      h2_quectel_call_watchdog(&modem);
      assert(t.polls == 1u && ended_events == ended + 1u);
      assert(last_call.call_id == id && !modem.call_hold);
      h2_quectel_handle_urc_line(&modem, "NO CARRIER");
      h2_quectel_call_watchdog(&modem);
      assert(t.polls == 1u && ended_events == ended + 1u);
    } else if (mode == 1u) {
      assert(h2_pal_modem_call_answer(&modem.platform, 1000u) == H2_PAL_OK);
      h2_quectel_handle_urc_line(&modem,
                                 "RING"); /* Delayed ring cannot rearm. */
      h2_quectel_call_watchdog(&modem);
      assert(t.polls == 0u &&
             last_call.state == H2_PAL_MODEM_CALL_STATE_ACTIVE);
    } else if (mode == 2u) {
      t.result = H2_PAL_ERR_TIMEOUT;
      h2_quectel_call_watchdog(&modem);
      assert(t.polls == 1u && ended_events == ended &&
             modem.incoming_call_id == id);
      t.result = H2_PAL_OK;
      h2_quectel_call_watchdog(&modem);
      assert(t.polls == 2u && ended_events == ended + 1u);
    } else if (mode == 3u) {
      h2_quectel_handle_urc_line(&modem, "^DSCI: 1,1,4,0,123,129");
      h2_quectel_call_watchdog(&modem);
      assert(t.polls == 0u);
      h2_quectel_handle_urc_line(&modem, "^DSCI: 1,1,6,0,123,129");
      h2_quectel_handle_urc_line(&modem, "RING");
      h2_quectel_call_watchdog(&modem);
      assert(t.polls == 1u && ended_events == ended + 2u);
    } else if (mode == 4u) {
      t.reply = "+CLCC: 7,1,0,0,0,\"123\",129\r\nOK\r\n";
      h2_quectel_call_watchdog(&modem);
      assert(last_call.state == H2_PAL_MODEM_CALL_STATE_ACTIVE &&
             last_call.call_id == id);
      h2_quectel_call_watchdog(&modem);
      assert(t.polls == 1u && ended_events == ended);
    } else if (mode == 5u) {
      t.reply = "+CLCC: bad\r\nOK\r\n";
      h2_quectel_call_watchdog(&modem);
      assert(ended_events == ended && modem.incoming_call_id == id);
      t.reply = "+CLCC: 8,1,4,0,0,\"456\",129\r\nOK\r\n";
      h2_quectel_call_watchdog(&modem);
      assert(ended_events == ended + 1u); /* Known modem ID 7 vanished. */
    } else if (mode == 6u) {
      t.urc = "^DSCI: 1,1,3,0,123,129";
      h2_quectel_call_watchdog(&modem);
      assert(last_call.state == H2_PAL_MODEM_CALL_STATE_ACTIVE &&
             ended_events == ended);
    } else if (mode == 7u) {
      assert(h2_pal_modem_call_hangup(&modem.platform, 1000u) == H2_PAL_OK);
      h2_quectel_call_watchdog(&modem);
      assert(t.polls == 0u && ended_events == ended + 1u);
    } else {
      assert(h2_pal_modem_close(&modem.platform, 1000u) == H2_PAL_OK);
      h2_quectel_call_watchdog(&modem);
      assert(t.polls == 0u);
    }
    assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
  }
}

static void test_empty_caller_id(const h2_pal_system_event_api_t* events) {
  const char* lines[] = {
      "+CLIP: \"\",129,,,,1",
      "+CLIP: \"\",145,,,,2",
      "+CLCC: 7,1,4,0,0,\"\",129",
      "+CLCC: 7,1,4,0,0,\"\",145",
  };
  for (size_t i = 0u; i < sizeof(lines) / sizeof(lines[0]); ++i) {
    h2_quectel_modem_t modem;
    const h2_quectel_modem_config_t config = {.command = command,
                                              .system_events = events};
    assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
    h2_quectel_handle_urc_line(&modem, "RING");
    const int32_t id = last_call.call_id;
    h2_quectel_handle_urc_line(&modem, lines[i]);
    assert(last_call.call_id == id && last_call.number[0] == '\0');
    assert(modem.observed_call.number[0] == '\0');
    h2_quectel_handle_urc_line(&modem, "+CLIP: \"+8613800138000\",145");
    assert(last_call.call_id == id &&
           strcmp(last_call.number, "+8613800138000") == 0);
    /* A later empty field must not erase an identity already learned. */
    h2_quectel_handle_urc_line(&modem, lines[i]);
    assert(last_call.call_id == id &&
           strcmp(last_call.number, "+8613800138000") == 0);
    assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
  }
}

static void test_watchdog_caller_id_update(
    const h2_pal_system_event_api_t* events) {
  h2_quectel_modem_t modem;
  watchdog_transport_t t = {
      .modem = &modem,
      .reply = "+CLCC: 7,1,4,0,0,\"13800138000\",129\r\nOK\r\n"};
  const h2_quectel_modem_config_t config = {
      .command = watchdog_command,
      .transport_user = &t,
      .system_events = events,
  };
  assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
  assert(h2_pal_modem_open(&modem.platform, 1000u) == H2_PAL_OK);
  h2_quectel_handle_urc_line(&modem, "RING");
  const int32_t id = last_call.call_id;
  const unsigned incoming = call_events, ended = ended_events,
                 changed = changed_events;

  /* CLCC can supply caller ID without a separate CLIP or state transition. */
  h2_quectel_call_watchdog(&modem);
  assert(call_events == incoming + 1u && ended_events == ended);
  assert(last_call.call_id == id && modem.incoming_modem_call_id == 7);
  assert(last_call.state == H2_PAL_MODEM_CALL_STATE_INCOMING);
  assert(strcmp(last_call.number, "13800138000") == 0);
  assert(strcmp(modem.observed_call.number, "13800138000") == 0);
  h2_quectel_call_watchdog(&modem);
  assert(call_events == incoming + 1u && changed_events == changed);

  /* Empty polls preserve caller ID; a known modem ID can change formatting. */
  t.reply = "+CLCC: 7,1,4,0,0,\"\",129\r\nOK\r\n";
  h2_quectel_call_watchdog(&modem);
  assert(call_events == incoming + 1u && ended_events == ended);
  assert(strcmp(modem.observed_call.number, "13800138000") == 0);
  t.reply = "+CLCC: 7,1,4,0,0,\"+8613800138000\",145\r\nOK\r\n";
  h2_quectel_call_watchdog(&modem);
  assert(call_events == incoming + 2u && last_call.call_id == id);
  assert(strcmp(last_call.number, "+8613800138000") == 0);
  h2_quectel_call_watchdog(&modem);
  assert(call_events == incoming + 2u && ended_events == ended);

  t.reply = "+CLCC: 7,1,0,0,0,\"13800138000\",129\r\nOK\r\n";
  h2_quectel_call_watchdog(&modem);
  assert(changed_events == changed + 1u && last_call.call_id == id);
  assert(last_call.state == H2_PAL_MODEM_CALL_STATE_ACTIVE);
  assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
}

static void test_watchdog_unbound_caller_id(
    const h2_pal_system_event_api_t* events) {
  static const struct {
    const char* clip;
    const char* clcc;
  } cases[] = {
      {"+CLIP: \"+8613800138000\",145",
       "+CLCC: 7,1,4,0,0,\"13800138000\",129\r\nOK\r\n"},
      {"+CLIP: \"13800138000\",129",
       "+CLCC: 7,1,4,0,0,\"+8613800138000\",145\r\nOK\r\n"},
      {"+CLIP: \"123\",129", "+CLCC: 7,1,4,0,0,\"456\",129\r\nOK\r\n"},
      {"+CLIP: \"123\",129",
       "+CLCC: 7,1,4,0,0,\"456\",129\r\n"
       "+CLCC: 8,1,5,0,0,\"789\",129\r\nOK\r\n"},
  };
  for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    h2_quectel_modem_t modem;
    watchdog_transport_t t = {.modem = &modem, .reply = cases[i].clcc};
    const h2_quectel_modem_config_t config = {
        .command = watchdog_command,
        .transport_user = &t,
        .system_events = events,
    };
    assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
    assert(h2_pal_modem_open(&modem.platform, 1000u) == H2_PAL_OK);
    h2_quectel_handle_urc_line(&modem, "RING");
    h2_quectel_handle_urc_line(&modem, cases[i].clip);
    const int32_t id = last_call.call_id;
    const unsigned incoming = call_events, ended = ended_events,
                   changed = changed_events;
    h2_quectel_call_watchdog(&modem);
    assert(ended_events == ended && modem.incoming_call_id == id);
    assert(call_events == incoming && changed_events == changed);
    assert(modem.incoming_modem_call_id == 0);
    /* Do not claim that different text identifies the same caller. */
    assert(strcmp(last_call.number, modem.observed_call.number) == 0);

    /* An actually empty call list still confirms remote disappearance. */
    t.reply = "OK\r\n";
    h2_quectel_call_watchdog(&modem);
    assert(ended_events == ended + 1u && last_call.call_id == id);
    assert(!modem.incoming_call_id && !modem.call_hold);
    assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
  }
}

typedef struct raw_watchdog_transport {
  const char* cursor;
  unsigned waited;
  unsigned timeouts;
  unsigned reads;
  int endless;
} raw_watchdog_transport_t;

static h2_pal_result_t watchdog_write(void* user, const uint8_t* data,
                                      size_t size, uint32_t timeout_ms,
                                      size_t* written) {
  raw_watchdog_transport_t* t = user;
  assert(size == strlen("AT+CLCC\r") && memcmp(data, "AT+CLCC\r", size) == 0);
  t->waited += timeout_ms;
  *written = size;
  return H2_PAL_OK;
}

static h2_pal_result_t watchdog_read(void* user, uint8_t* data, size_t size,
                                     uint32_t timeout_ms, size_t* got) {
  raw_watchdog_transport_t* t = user;
  assert(size == 1u);
  t->waited += timeout_ms;
  *got = 0u;
  t->reads++;
  if (t->endless) {
    *data = (uint8_t)t->endless;
    *got = 1u;
    return H2_PAL_OK;
  }
  if (t->timeouts != 0u) {
    t->timeouts--;
    return H2_PAL_ERR_TIMEOUT;
  }
  if (*t->cursor == '\0') {
    return H2_PAL_ERR_TIMEOUT;
  }
  *data = (uint8_t)*t->cursor++;
  *got = 1u;
  return H2_PAL_OK;
}

static void test_raw_watchdog(const h2_pal_system_event_api_t* events) {
  for (unsigned mode = 0u; mode < 2u; mode++) {
    h2_quectel_modem_t modem;
    raw_watchdog_transport_t t = {.cursor = mode ? "" : "OK\r\n",
                                  .timeouts = 20u};
    const h2_quectel_modem_config_t config = {
        .read = watchdog_read,
        .write = watchdog_write,
        .transport_user = &t,
        .system_events = events,
    };
    assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
    modem.opened = 1u; /* Isolate watchdog I/O from prepare commands. */
    h2_quectel_handle_urc_line(&modem, "RING");
    unsigned ended = ended_events;
    h2_quectel_call_watchdog(&modem);
    assert(t.waited <= H2_QUECTEL_RING_POLL_TIMEOUT_MS);
    assert(ended_events == ended + (mode ? 0u : 1u));
    assert(modem.operation_depth == 0u && !modem.call_poll_running);
    modem.opened = 0u;
    assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
  }
}

static void test_raw_voice_call_list(const h2_pal_system_event_api_t* events) {
  const char* reply =
      "+CLCC: 1,0,0,1,0,\"\",128\r\n"
      "+CLCC: 2,0,0,1,0,\"\",128\r\n"
      "+CLCC: 3,0,0,1,0,\"\",128\r\n"
      "+CLCC: 4,0,0,1,0,\"\",128\r\n"
      "+CLCC: 7,1,4,0,0,\"123\",129\r\nOK\r\n";
  for (unsigned watchdog = 0u; watchdog < 2u; ++watchdog) {
    h2_quectel_modem_t modem;
    raw_watchdog_transport_t transport = {.cursor = reply};
    const h2_quectel_modem_config_t config = {.read = watchdog_read,
                                              .write = watchdog_write,
                                              .transport_user = &transport,
                                              .system_events = events};
    assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
    modem.opened = 1u;
    if (watchdog) {
      h2_quectel_handle_urc_line(&modem, "RING");
      h2_quectel_call_watchdog(&modem);
    } else {
      h2_pal_modem_call_status_t status;
      assert(h2_pal_modem_get_call_status(&modem.platform, &status) ==
             H2_PAL_OK);
      assert(status.state == H2_PAL_MODEM_CALL_STATE_INCOMING);
      assert(strcmp(status.number, "123") == 0);
    }
    assert(last_call.state == H2_PAL_MODEM_CALL_STATE_INCOMING);
    assert(strcmp(last_call.number, "123") == 0);
    assert(modem.incoming_modem_call_id == 7);
    assert(modem.operation_depth == 0u);
    modem.opened = 0u;
    assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
  }
}

static void test_unterminated_raw_line(void) {
  const int bytes[] = {'x', '\r'};
  for (unsigned i = 0u; i < 2u; i++) {
    h2_quectel_modem_t modem;
    raw_watchdog_transport_t t = {.endless = bytes[i]};
    const h2_quectel_modem_config_t config = {
        .read = watchdog_read,
        .write = watchdog_write,
        .transport_user = &t,
    };
    assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
    modem.opened = 1u;
    h2_pal_modem_call_status_t status;
    assert(h2_pal_modem_get_call_status(&modem.platform, &status) ==
           H2_PAL_ERR_TRUNCATED);
    /* Streaming responses use the collector's line capacity. An endless
     * unterminated line must still stop and release the operation lock. */
    assert(t.reads == H2_QUECTEL_AT_LINE_MAX * 2u &&
           modem.operation_depth == 0u);
    modem.opened = 0u;
    assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
  }
}

h2_pal_result_t h2_quectel_at_exchange(h2_quectel_modem_t* modem,
                                       const char* cmd,
                                       h2_quectel_response_t* response,
                                       int allow_connect);

static h2_pal_result_t cpin_raw_write(void* user, const uint8_t* data,
                                      size_t size, uint32_t timeout_ms,
                                      size_t* written) {
  (void)user;
  (void)timeout_ms;
  assert(size == strlen("AT+CPIN?\r") && memcmp(data, "AT+CPIN?\r", size) == 0);
  *written = size;
  return H2_PAL_OK;
}

static void test_delayed_raw_cpin(const h2_pal_system_event_api_t* events) {
  h2_quectel_modem_t modem;
  raw_watchdog_transport_t transport = {.cursor = ""};
  h2_quectel_modem_config_t config = {
      .read = watchdog_read,
      .write = cpin_raw_write,
      .transport_user = &transport,
      .system_events = events,
  };
  assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
  h2_quectel_response_t response;
  assert(h2_quectel_at_exchange(&modem, "AT+CPIN?", &response, 0) ==
         H2_PAL_ERR_TIMEOUT);
  h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,0");
  unsigned ready = sim_ready_events;
  /* This old reply is indistinguishable from the next probe's reply. */
  transport.cursor = "+CPIN: READY\r\nOK\r\n";
  assert(h2_quectel_at_exchange(&modem, "AT+CPIN?", &response, 0) == H2_PAL_OK);
  assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_ABSENT &&
         sim_ready_events == ready);
  h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,1");
  transport.cursor = "+CPIN: READY\r\nOK\r\n";
  assert(h2_quectel_at_exchange(&modem, "AT+CPIN?", &response, 0) == H2_PAL_OK);
  assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_READY &&
         sim_ready_events == ready + 1u);
  /* A real modem reset establishes a new serial session. */
  h2_quectel_handle_urc_line(&modem, "RDY");
  h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,0");
  transport.cursor = "+CPIN: READY\r\nOK\r\n";
  assert(h2_quectel_at_exchange(&modem, "AT+CPIN?", &response, 0) == H2_PAL_OK);
  assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_READY &&
         sim_ready_events == ready + 2u);
  assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
}

static unsigned presence_queries, pin_queries;
static h2_pal_result_t cycle_command(void* user, const char* cmd,
                                     char* response, size_t size,
                                     uint32_t timeout) {
  const char* text = NULL;
  if (strcmp(cmd, "AT+CGMM") == 0) text = "EC800M\r\nOK\r\n";
  if (strcmp(cmd, "AT+QSIMDET?") == 0) text = "+QSIMDET: 1,1\r\nOK\r\n";
  if (strcmp(cmd, "AT+QSIMSTAT?") == 0) {
    presence_queries++;
    text = "+QSIMSTAT: 1,1\r\nOK\r\n";
  }
  if (strcmp(cmd, "AT+CPIN?") == 0) pin_queries++;
  if (text == NULL) return command(user, cmd, response, size, timeout);
  assert(size > strlen(text));
  strcpy(response, text);
  return H2_PAL_OK;
}

static void test_board_power_cycles(const h2_pal_system_event_api_t* events) {
  h2_quectel_modem_t modem;
  const h2_quectel_modem_config_t config = {.command = cycle_command,
                                            .system_events = events};
  assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
  /* Synchronous fixture; production supplies the recursive PAL locks. */
  modem.config.sim_hotplug = 1u;
  modem.config.sim_insert_level = 1u;
  for (unsigned cycle = 0; cycle < 4u; ++cycle) {
    h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,0");
    assert(modem.sim_presence == 2u);
    assert(h2_quectel_modem_transport_closed(&modem) == H2_PAL_OK);
    assert(!modem.sim_seen && !modem.sim_presence && !modem.prepared);
    h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,1");
    h2_quectel_handle_urc_line(&modem, "+CPIN: READY");
    h2_quectel_sim_recover(&modem);
    assert(!modem.sim_poll_remaining && !modem.sim_seen);
    unsigned ready = sim_ready_events;
    assert(h2_pal_modem_open(&modem.platform, 1000u) == H2_PAL_OK);
    assert(presence_queries == cycle + 1u && pin_queries >= cycle + 1u);
    assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_READY);
    assert(sim_ready_events == ready + 1u);
    unsigned absent = sim_absent_events;
    h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,0");
    assert(sim_absent_events == absent + 1u);
    h2_quectel_handle_urc_line(&modem, "+CPIN: READY");
    assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_ABSENT);
    assert(sim_ready_events == ready + 1u);
    h2_quectel_sim_recover(&modem);
    assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_READY);
    h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,0");
    h2_quectel_handle_urc_line(&modem, "+QSIMSTAT: 1,1");
    h2_quectel_sim_recover(&modem);
    assert(modem.sim_state == H2_PAL_MODEM_SIM_STATE_READY);
    assert(sim_ready_events == ready + 3u);
    h2_pal_modem_status_t status;
    assert(h2_pal_modem_get_status(&modem.platform, &status) == H2_PAL_OK);
    assert(status.registration == H2_PAL_MODEM_REGISTRATION_HOME);
  }
  h2_quectel_modem_transport_closed(&modem);
  assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
}

typedef struct {
  const char* pdp;
  const char* context;
  unsigned writes;
} pdp_fixture_t;

static h2_pal_result_t pdp_command(void* user, const char* cmd, char* response,
                                   size_t response_size, uint32_t timeout_ms) {
  pdp_fixture_t* fixture = user;
  if (strncmp(cmd, "AT+CGDCONT=", 11u) == 0) {
    assert(fixture->writes++ == 0u);
    assert(strcmp(cmd, fixture->pdp) == 0);
  } else if (strncmp(cmd, "AT+QICSGP=", 10u) == 0) {
    assert(fixture->writes++ == 1u);
    assert(strcmp(cmd, fixture->context) == 0);
  }
  return command(NULL, cmd, response, response_size, timeout_ms);
}

static void test_pdp_type_commands(void) {
  pdp_fixture_t rows[] = {
      {"AT+CGDCONT=1,\"IP\",\"internet\"",
       "AT+QICSGP=1,1,\"internet\",\"user\",\"pw\",1", 0u},
      {"AT+CGDCONT=1,\"IPV6\",\"internet\"",
       "AT+QICSGP=1,2,\"internet\",\"user\",\"pw\",1", 0u},
      {"AT+CGDCONT=1,\"IPV4V6\",\"internet\"",
       "AT+QICSGP=1,3,\"internet\",\"user\",\"pw\",1", 0u},
  };
  const h2_pal_modem_apn_config_t apn = {"internet", "user", "pw"};
  for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
    const h2_quectel_modem_config_t config = {.command = pdp_command,
                                              .transport_user = &rows[i]};
    h2_quectel_modem_t modem;
    assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
    const h2_pal_result_t rc =
        i == 0u ? h2_quectel_modem_set_apn(&modem.platform, &apn)
                : h2_quectel_modem_set_apn_with_pdp(
                      &modem.platform, &apn, (h2_quectel_pdp_type_t)(i + 1u));
    assert(rc == H2_PAL_OK && rows[i].writes == 2u);
    assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
  }
}

int main(void) {
  test_pdp_type_commands();
  test_unterminated_raw_line();
  const h2_pal_system_event_vtable_t vtable = {.post = post};
  const h2_pal_system_event_api_t events = {.vtable = &vtable};
  const h2_quectel_modem_config_t config = {.command = command,
                                            .system_events = &events};
  h2_quectel_modem_t modem;
  assert(h2_quectel_modem_init(&modem, &config) == H2_PAL_OK);
  for (unsigned iteration = 0u; iteration < 1000u; iteration++) {
    h2_quectel_handle_urc_line(&modem, "+CREG: 1");
    h2_quectel_handle_urc_line(&modem, "+CGATT: 1");
    h2_quectel_handle_urc_line(&modem, "+CSQ: 20,99");
  }
  assert(registration_events == 1u && packet_events == 1u &&
         signal_events == 1u);
  h2_quectel_handle_urc_line(&modem, "+CREG: 2");
  h2_quectel_handle_urc_line(&modem, "+CREG: 1");
  h2_quectel_handle_urc_line(&modem, "+CGATT: 0");
  h2_quectel_handle_urc_line(&modem, "+CGATT: 1");
  h2_quectel_handle_urc_line(&modem, "+CSQ: 21,99");
  h2_quectel_handle_urc_line(&modem, "+CSQ: 20,99");
  assert(registration_events == 3u && packet_events == 3u &&
         signal_events == 3u);
  for (unsigned iteration = 0u; iteration < 1000u; iteration++) {
    h2_pal_modem_status_t status;
    h2_pal_modem_signal_t signal;
    assert(h2_pal_modem_get_status(&modem.platform, &status) == H2_PAL_OK);
    assert(h2_pal_modem_get_signal(&modem.platform, &signal) == H2_PAL_OK);
    /* CR/LF-terminated command-mode replies reach the parsers. */
    assert(status.registration == H2_PAL_MODEM_REGISTRATION_HOME);
    assert(status.packet == H2_PAL_MODEM_PACKET_ATTACHED);
    assert(signal.rssi_dbm == -73);
  }
  assert(registration_events == 3u && packet_events == 3u &&
         signal_events == 3u);
  h2_quectel_handle_urc_line(&modem, "RING");
  h2_quectel_handle_urc_line(&modem, "RING");
  assert(call_events == 2u);
  assert(h2_quectel_modem_deinit(&modem) == H2_PAL_OK);
  test_raw_watchdog(&events);
  test_raw_voice_call_list(&events);
  test_ring_watchdog(&events);
  test_empty_caller_id(&events);
  test_watchdog_caller_id_update(&events);
  test_watchdog_unbound_caller_id(&events);
  test_delayed_raw_cpin(&events);
  test_dsci(&events);
  test_dsci_during_command(&events);
  test_polled_voice_call_list(&events);
  test_polled_voice_disappearance(&events);
  test_nonvoice_clcc_urcs(&events);
  test_watchdog_voice_call_list(&events);
  test_sim_absent_rx(&events);
  test_insertion_recovery(&events);
  test_missing_insertion(&events);
  test_board_power_cycles(&events);
  return 0;
}
