#include "h2_corehttp_internal.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

static const char* method_name(h2_pal_http_method_t method, size_t* out_len) {
  const char* name = NULL;
  switch (method) {
    case H2_PAL_HTTP_GET:
      name = "GET";
      break;
    case H2_PAL_HTTP_POST:
      name = "POST";
      break;
    case H2_PAL_HTTP_PUT:
      name = "PUT";
      break;
    case H2_PAL_HTTP_PATCH:
      name = "PATCH";
      break;
    case H2_PAL_HTTP_DELETE:
      name = "DELETE";
      break;
    case H2_PAL_HTTP_HEAD:
      name = "HEAD";
      break;
    case H2_PAL_HTTP_OPTIONS:
      name = "OPTIONS";
      break;
    default:
      break;
  }
  if (name != NULL && out_len != NULL) {
    *out_len = strlen(name);
  }
  return name;
}

static uint32_t corehttp_zero_time_ms(void) { return 0u; }

static bool ascii_span_equal_ci(const char* data, size_t len,
                                const char* literal) {
  size_t literal_len = strlen(literal);
  if (data == NULL || len != literal_len) {
    return false;
  }
  for (size_t index = 0u; index < len; ++index) {
    char value = data[index];
    if (value >= 'A' && value <= 'Z') {
      value = (char)(value - 'A' + 'a');
    }
    if (value != literal[index]) {
      return false;
    }
  }
  return true;
}

static h2_pal_result_t validate_span(const char* data, size_t len,
                                     bool reject_colon) {
  if (data == NULL && len != 0u) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  for (size_t index = 0u; index < len; ++index) {
    unsigned char value = (unsigned char)data[index];
    if (value == 0u || value == '\r' || value == '\n' ||
        (reject_colon && value == ':')) {
      return H2_PAL_ERR_INVALID_ARG;
    }
  }
  return H2_PAL_OK;
}

static bool header_name_char_valid(unsigned char value) {
  return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
         (value >= '0' && value <= '9') || value == '!' || value == '#' ||
         value == '$' || value == '%' || value == '&' || value == '\'' ||
         value == '*' || value == '+' || value == '-' || value == '.' ||
         value == '^' || value == '_' || value == '`' || value == '|' ||
         value == '~';
}

static h2_pal_result_t validate_header(const h2_pal_http_header_t* header) {
  if (header->name.data == NULL || header->name.len == 0u ||
      (header->value.data == NULL && header->value.len != 0u)) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  for (size_t index = 0u; index < header->name.len; ++index) {
    if (!header_name_char_valid((unsigned char)header->name.data[index])) {
      return H2_PAL_ERR_INVALID_ARG;
    }
  }
  for (size_t index = 0u; index < header->value.len; ++index) {
    unsigned char value = (unsigned char)header->value.data[index];
    if ((value < 0x20u && value != '\t') || value == 0x7fu) {
      return H2_PAL_ERR_INVALID_ARG;
    }
  }
  return H2_PAL_OK;
}

static h2_pal_result_t validate_request(const h2_pal_http_request_t* request) {
  size_t unused = 0u;
  if (request == NULL || request->url.data == NULL || request->url.len == 0u ||
      method_name(request->method, &unused) == NULL ||
      (request->header_count > 0u && request->headers == NULL) ||
      (request->body_len > 0u && request->body == NULL) ||
      request->body_len > (size_t)INT32_MAX ||
      (request->chunk_buf_cap > 0u && request->chunk_buf == NULL) ||
      (request->response_buf_cap > 0u && request->response_buf == NULL)) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  h2_pal_result_t rc =
      validate_span(request->url.data, request->url.len, false);
  if (rc != H2_PAL_OK) {
    return rc;
  }
  for (size_t index = 0u; index < request->url.len; ++index) {
    unsigned char value = (unsigned char)request->url.data[index];
    if (value <= 0x20u || value == 0x7fu) {
      return H2_PAL_ERR_INVALID_ARG;
    }
  }
  for (size_t index = 0u; index < request->header_count; ++index) {
    const h2_pal_http_header_t* header = &request->headers[index];
    rc = validate_header(header);
    if (rc != H2_PAL_OK ||
        ascii_span_equal_ci(header->name.data, header->name.len, "host") ||
        ascii_span_equal_ci(header->name.data, header->name.len,
                            "content-length") ||
        ascii_span_equal_ci(header->name.data, header->name.len,
                            "transfer-encoding")) {
      return H2_PAL_ERR_INVALID_ARG;
    }
  }
  return H2_PAL_OK;
}

static h2_pal_result_t remaining_until_ms(h2_corehttp_exchange_t* exchange,
                                          uint64_t deadline, bool slice,
                                          uint32_t* out_ms) {
  if (h2_pal_http_request_is_canceled(exchange->request)) {
    return H2_PAL_ERR_CLOSED;
  }
  uint64_t now_ms = 0u;
  h2_pal_result_t rc =
      h2_pal_time_get_monotonic_ms(exchange->provider->config.time, &now_ms);
  if (rc != H2_PAL_OK) {
    return rc;
  }
  if (h2_pal_time_deadline_expired(now_ms, deadline)) {
    return H2_PAL_ERR_TIMEOUT;
  }
  uint64_t remaining = deadline - now_ms;
  if (remaining > UINT32_MAX) {
    remaining = UINT32_MAX;
  }
  uint32_t value = (uint32_t)remaining;
  if (slice && value > exchange->provider->config.io_slice_ms) {
    value = exchange->provider->config.io_slice_ms;
  }
  if (value == 0u) {
    return H2_PAL_ERR_TIMEOUT;
  }
  *out_ms = value;
  return H2_PAL_OK;
}

#ifdef H2_COREHTTP_TRACE_TIMING
static uint64_t trace_now(h2_corehttp_exchange_t* exchange) {
  uint64_t now = 0u;
  (void)h2_pal_time_get_monotonic_ms(exchange->provider->config.time, &now);
  return now;
}

static uint64_t trace_phase(h2_corehttp_exchange_t* exchange, const char* phase,
                            uint64_t started, int rc) {
  uint64_t now = trace_now(exchange);
  char message[192];
  (void)snprintf(
      message, sizeof(message),
      "stage=http_timing phase=%s elapsed_ms=%llu remaining_ms=%llu rc=%d",
      phase, (unsigned long long)(now >= started ? now - started : 0u),
      (unsigned long long)(now < exchange->deadline_ms
                               ? exchange->deadline_ms - now
                               : 0u),
      rc);
  (void)h2_pal_log_write(exchange->provider->config.log, H2_PAL_LOG_INFO,
                         "corehttp", message);
  return trace_now(exchange);
}
#define H2_COREHTTP_TRACE_BEGIN(exchange) \
  uint64_t trace_started = trace_now(exchange)
#define H2_COREHTTP_TRACE_PHASE(exchange, phase, rc) \
  trace_started = trace_phase(exchange, phase, trace_started, rc)
#else
#define H2_COREHTTP_TRACE_BEGIN(exchange) ((void)0)
#define H2_COREHTTP_TRACE_PHASE(exchange, phase, rc) ((void)0)
#endif

static h2_pal_result_t resolve_transport(h2_corehttp_exchange_t* exchange,
                                         const char* host,
                                         h2_pal_net_family_t family,
                                         h2_pal_net_addr_list_t* addresses) {
  const h2_pal_net_api_t* net = exchange->provider->config.net;
  exchange->stage = "dns";
  h2_pal_net_resolver_t* resolver = NULL;
  h2_pal_result_t rc =
      h2_pal_net_resolve_start_family(net, host, family, &resolver);
  bool multiple = rc != H2_PAL_ERR_UNSUPPORTED;
  if (!multiple) {
    rc = h2_pal_net_resolve_start(net, host, &resolver);
  }
  if (rc != H2_PAL_OK) {
    return rc;
  }
  for (;;) {
    uint32_t timeout_ms = 0u;
    rc = remaining_until_ms(exchange, exchange->connect_deadline_ms, true,
                            &timeout_ms);
    if (rc != H2_PAL_OK) {
      break;
    }
    if (multiple) {
      rc = h2_pal_net_resolve_poll_all(net, resolver, addresses, timeout_ms);
    } else {
      rc = h2_pal_net_resolve_poll(net, resolver, &addresses->addrs[0],
                                   timeout_ms);
      addresses->count = rc == H2_PAL_OK ? 1u : 0u;
    }
    if (rc != H2_PAL_ERR_TIMEOUT && rc != H2_PAL_ERR_WOULD_BLOCK) {
      break;
    }
  }
  h2_pal_net_resolve_close(net, resolver);
  return rc;
}

/* Start both DNS queries independently. A dropped query must not hold a
 * usable answer until the TCP/TLS connection deadline. */
static h2_pal_result_t resolve_dual_stack(h2_corehttp_exchange_t* exchange,
                                          const char* host,
                                          h2_pal_net_addr_list_t* addresses,
                                          bool* retry_ipv6) {
  const h2_pal_net_api_t* net = exchange->provider->config.net;
  const h2_pal_net_family_t families[] = {H2_PAL_NET_FAMILY_IPV4,
                                          H2_PAL_NET_FAMILY_IPV6};
  h2_pal_net_resolver_t* queries[2] = {NULL, NULL};
  h2_pal_net_addr_list_t answers[2] = {0};
  h2_pal_result_t rc = H2_PAL_ERR_NOT_FOUND;
  uint64_t deadline = exchange->connect_deadline_ms;
  bool first_answer = true;
  for (size_t i = 0; i < 2u; ++i) {
    h2_pal_result_t start =
        h2_pal_net_resolve_start_family(net, host, families[i], &queries[i]);
    if (start != H2_PAL_OK) rc = start;
  }
  while (queries[0] != NULL || queries[1] != NULL) {
    uint32_t wait_ms = 0u;
    rc = remaining_until_ms(exchange, deadline, true, &wait_ms);
    if (rc != H2_PAL_OK) break;
    for (size_t i = 0; i < 2u; ++i) {
      if (queries[i] == NULL) continue;
      /* Sample A first, then wait briefly on the other pending query. */
      uint32_t poll_ms = i == 0u && queries[1] != NULL ? 0u : wait_ms;
      if (poll_ms > 25u) poll_ms = 25u;
      rc = h2_pal_net_resolve_poll_all(net, queries[i], &answers[i], poll_ms);
      if (rc == H2_PAL_ERR_TIMEOUT || rc == H2_PAL_ERR_WOULD_BLOCK) continue;
      h2_pal_net_resolve_close(net, queries[i]);
      queries[i] = NULL;
      if (rc != H2_PAL_OK || answers[i].count > H2_PAL_NET_ADDR_MAX) {
        answers[i].count = 0u;
        continue;
      }
      if (first_answer && answers[i].count != 0u) {
        first_answer = false;
        uint64_t now = 0u;
        rc =
            h2_pal_time_get_monotonic_ms(exchange->provider->config.time, &now);
        if (rc != H2_PAL_OK) {
          deadline = 0u;
          break;
        }
        /* Leave connection budget after DNS even when a family stalls. */
        uint64_t grace = (deadline > now ? deadline - now : 0u) / 4u;
        if (grace > 100u) grace = 100u;
        deadline = h2_pal_time_deadline_ms(now, (uint32_t)grace);
      }
    }
  }
  *retry_ipv6 = queries[1] != NULL;
  for (size_t i = 0; i < 2u; ++i) {
    if (queries[i] != NULL) h2_pal_net_resolve_close(net, queries[i]);
    for (size_t j = 0; j < answers[i].count; ++j) {
      if (answers[i].addrs[j].family != families[i]) continue;
      if (addresses->count == H2_PAL_NET_ADDR_MAX) {
        addresses->truncated = 1u;
        if (i == 1u && addresses->addrs[addresses->count - 1u].family !=
                           H2_PAL_NET_FAMILY_IPV6)
          addresses->addrs[addresses->count - 1u] = answers[i].addrs[j];
        break;
      }
      addresses->addrs[addresses->count++] = answers[i].addrs[j];
    }
    addresses->truncated |= answers[i].truncated;
  }
  if (h2_pal_http_request_is_canceled(exchange->request))
    return H2_PAL_ERR_CLOSED;
  return addresses->count != 0u ? H2_PAL_OK
         : rc != H2_PAL_OK      ? rc
                                : H2_PAL_ERR_NOT_FOUND;
}

static h2_pal_result_t wrap_transport(h2_corehttp_exchange_t* exchange,
                                      const h2_corehttp_url_t* url,
                                      uint64_t deadline) {
  uint32_t timeout_ms = 0u;
  h2_pal_result_t rc =
      remaining_until_ms(exchange, deadline, false, &timeout_ms);
  if (rc != H2_PAL_OK || !url->secure) return rc;
  exchange->stage = "tls_wrap";
  h2_pal_net_tls_config_t tls = {
      .server_name = url->host,
      .alpn = "http/1.1",
      .root_ca_pem = exchange->provider->config.root_ca_pem,
      .root_ca_pem_len = exchange->provider->config.root_ca_pem_len,
      .verify = exchange->provider->config.tls_verify,
  };
  h2_pal_net_socket_t tls_socket = -1;
  rc = h2_pal_net_tls_wrap(exchange->provider->config.net, exchange->socket,
                           &tls, timeout_ms, &tls_socket);
  if (rc != H2_PAL_OK) return rc;
  exchange->socket = tls_socket;
  /* Native setup/crypto may finish after the connection deadline. */
  return remaining_until_ms(exchange, deadline, false, &timeout_ms);
}

static h2_pal_result_t open_transport(h2_corehttp_exchange_t* exchange,
                                      const h2_corehttp_url_t* url) {
  H2_COREHTTP_TRACE_BEGIN(exchange);
  exchange->stage = "connect";
  uint64_t started_ms = 0u;
  h2_pal_result_t rc = h2_pal_time_get_monotonic_ms(
      exchange->provider->config.time, &started_ms);
  if (rc != H2_PAL_OK) return rc;
  uint32_t connect_timeout_ms =
      exchange->request->connect_timeout_ms > 0
          ? (uint32_t)exchange->request->connect_timeout_ms
          : exchange->provider->config.default_connect_timeout_ms;
  exchange->connect_deadline_ms =
      h2_pal_time_deadline_ms(started_ms, connect_timeout_ms);
  if (exchange->connect_deadline_ms > exchange->deadline_ms)
    exchange->connect_deadline_ms = exchange->deadline_ms;
  if (h2_pal_time_deadline_expired(started_ms, exchange->connect_deadline_ms))
    return H2_PAL_ERR_TIMEOUT;
  const h2_pal_net_api_t* net = exchange->provider->config.net;
  h2_pal_net_addr_t sources[2] = {{0}, {0}};
  h2_pal_result_t source_results[2] = {H2_PAL_ERR_UNAVAILABLE,
                                       H2_PAL_ERR_UNAVAILABLE};
  bool explicit_interface = exchange->request->interface_name != NULL &&
                            exchange->request->interface_name[0] != '\0';
  const h2_pal_net_ip_mode_t mode = h2_pal_net_get_ip_mode(net);
  const bool dual = mode == H2_PAL_NET_IP_MODE_DUAL_IPV4_FIRST;
  const bool strict = mode == H2_PAL_NET_IP_MODE_IPV6_ONLY;
  h2_pal_netif_status_t selected = {0};
  const h2_pal_netif_api_t* netif =
      dual || strict ? exchange->provider->config.netif : NULL;
  if (!explicit_interface && netif != NULL) {
    exchange->stage = "bind";
    rc = h2_pal_netif_get_status(netif, NULL, &selected);
    if (rc != H2_PAL_OK) return rc;
    if (!h2_pal_netif_status_is_usable(&selected))
      return H2_PAL_ERR_UNAVAILABLE;
    if (selected.ipv4.family == H2_PAL_NET_FAMILY_IPV4) {
      sources[0] = selected.ipv4;
      source_results[0] = H2_PAL_OK;
    }
    if (selected.ipv6.family == H2_PAL_NET_FAMILY_IPV6) {
      sources[1] = selected.ipv6;
      source_results[1] = H2_PAL_OK;
    }
  }
  if (explicit_interface) {
    exchange->stage = "bind";
    if (net->vtable != NULL && net->vtable->get_host_addr_family != NULL) {
      const h2_pal_net_family_t families[2] = {H2_PAL_NET_FAMILY_IPV4,
                                               H2_PAL_NET_FAMILY_IPV6};
      for (size_t index = 0u; index < 2u; ++index) {
        source_results[index] = h2_pal_net_get_host_addr_family(
            net, exchange->request->interface_name, families[index],
            &sources[index]);
        if (source_results[index] == H2_PAL_OK &&
            sources[index].family != families[index])
          source_results[index] = H2_PAL_ERR_FORMAT;
      }
    } else {
      h2_pal_net_addr_t source = {0};
      h2_pal_result_t found = h2_pal_net_get_host_addr(
          net, exchange->request->interface_name, &source);
      if (found != H2_PAL_OK) return found;
      if (source.family != H2_PAL_NET_FAMILY_IPV4 &&
          source.family != H2_PAL_NET_FAMILY_IPV6)
        return H2_PAL_ERR_FORMAT;
      size_t index = source.family == H2_PAL_NET_FAMILY_IPV6 ? 1u : 0u;
      sources[index] = source;
      source_results[index] = H2_PAL_OK;
    }
    if (source_results[0] != H2_PAL_OK && source_results[1] != H2_PAL_OK)
      return source_results[0];
  }
  h2_pal_net_addr_list_t addresses = {0};
  h2_pal_net_family_t family = H2_PAL_NET_FAMILY_ANY;
  const bool bind_default = !explicit_interface && netif != NULL;
  if (dual && (explicit_interface || bind_default)) {
    if (source_results[0] != H2_PAL_OK) family = H2_PAL_NET_FAMILY_IPV6;
    if (source_results[1] != H2_PAL_OK ||
        (source_results[0] == H2_PAL_OK && sources[1].scope_id != 0u &&
         strchr(url->host, ':') == NULL))
      family = H2_PAL_NET_FAMILY_IPV4;
  }
  if (strict) family = H2_PAL_NET_FAMILY_IPV6;
  exchange->stage = "dns";
  bool retry_ipv6 = false;
  if (dual && family == H2_PAL_NET_FAMILY_ANY &&
      net->vtable->resolve_start_family != NULL &&
      net->vtable->resolve_poll_all != NULL) {
    rc = resolve_dual_stack(exchange, url->host, &addresses, &retry_ipv6);
  } else {
    rc = resolve_transport(exchange, url->host, family, &addresses);
  }
  H2_COREHTTP_TRACE_PHASE(exchange, "dns", rc);
  if (rc != H2_PAL_OK) return rc;
  if (addresses.count == 0u || addresses.count > H2_PAL_NET_ADDR_MAX) {
    return H2_PAL_ERR_FORMAT;
  }
  bool ipv6 = false;
  for (size_t i = 0; i < addresses.count; ++i) {
    ipv6 |= addresses.addrs[i].family == H2_PAL_NET_FAMILY_IPV6;
  }
  uint64_t ipv4_deadline = 0u;
  for (size_t candidate = 0u;; ++candidate) {
    if (candidate == addresses.count) {
      if (!retry_ipv6) break;
      retry_ipv6 = false;
      exchange->stage = "dns";
      memset(&addresses, 0, sizeof(addresses));
      rc = resolve_transport(exchange, url->host, H2_PAL_NET_FAMILY_IPV6,
                             &addresses);
      if (rc != H2_PAL_OK) break;
      if (addresses.count == 0u || addresses.count > H2_PAL_NET_ADDR_MAX)
        return H2_PAL_ERR_FORMAT;
      candidate = 0u;
    }
    h2_pal_net_addr_t remote = addresses.addrs[candidate];
    if (strict && remote.family != H2_PAL_NET_FAMILY_IPV6) {
      rc = H2_PAL_ERR_NOT_FOUND;
      continue;
    }
    remote.port = url->port;
    h2_pal_net_bind_t bind = {0};
    h2_pal_net_bind_t* bind_ptr = NULL;
    if (explicit_interface || bind_default) {
      exchange->stage = "bind";
      size_t index = remote.family == H2_PAL_NET_FAMILY_IPV6 ? 1u : 0u;
      bind.type =
          bind_default ? H2_PAL_NET_BIND_NETIF : H2_PAL_NET_BIND_SOURCE_ADDR;
      bind.netif = bind_default ? &selected.ref : NULL;
      rc = source_results[index];
      if (rc != H2_PAL_OK) {
        continue;
      }
      bind.source_addr = sources[index];
      bind.source_addr.port = 0u;
      bind_ptr = &bind;
    }
    uint64_t started = 0u;
    rc =
        h2_pal_time_get_monotonic_ms(exchange->provider->config.time, &started);
    if (rc != H2_PAL_OK) {
      return rc;
    }
    /* Reserve a single IPv4 window across all A answers and TLS. */
    if (started >= exchange->connect_deadline_ms) {
      return H2_PAL_ERR_TIMEOUT;
    }
    uint64_t candidate_deadline = exchange->connect_deadline_ms;
    if (dual && (ipv6 || retry_ipv6) &&
        remote.family == H2_PAL_NET_FAMILY_IPV4) {
      if (ipv4_deadline == 0u) {
        uint64_t window = (candidate_deadline - started) / 2u;
        if (window > 750u) window = 750u;
        ipv4_deadline = h2_pal_time_deadline_ms(started, (uint32_t)window);
      }
      candidate_deadline = ipv4_deadline;
      if (started >= candidate_deadline) {
        rc = H2_PAL_ERR_TIMEOUT;
        continue;
      }
    }
    if (bind_ptr != NULL && remote.family == H2_PAL_NET_FAMILY_IPV6 &&
        (dual || strict) && bind.source_addr.scope_id != 0u) {
      if (remote.ip[0] != 0xfeu || (remote.ip[1] & 0xc0u) != 0x80u ||
          (remote.scope_id != 0u &&
           remote.scope_id != bind.source_addr.scope_id)) {
        rc = H2_PAL_ERR_UNAVAILABLE;
        continue;
      }
      remote.scope_id = bind.source_addr.scope_id;
    }
    exchange->stage = "tcp_open";
    rc = h2_pal_net_tcp_open_bound(net, remote.family, bind_ptr,
                                   &exchange->socket);
    if (rc != H2_PAL_OK) {
      continue;
    }
    exchange->stage = "tcp_connect";
    for (;;) {
      uint32_t timeout_ms = 0u;
      rc = remaining_until_ms(exchange, candidate_deadline, true, &timeout_ms);
      if (rc != H2_PAL_OK) break;
      rc = h2_pal_net_tcp_connect(net, exchange->socket, &remote, timeout_ms);
      if (rc != H2_PAL_ERR_TIMEOUT && rc != H2_PAL_ERR_WOULD_BLOCK) {
        break;
      }
    }
    H2_COREHTTP_TRACE_PHASE(exchange, "tcp", rc);
    if (rc == H2_PAL_OK) {
      rc = wrap_transport(exchange, url, candidate_deadline);
      if (url->secure) H2_COREHTTP_TRACE_PHASE(exchange, "tls", rc);
      if (rc == H2_PAL_OK || mode == H2_PAL_NET_IP_MODE_LEGACY) return rc;
    }
    h2_pal_net_close(net, exchange->socket);
    exchange->socket = -1;
    if (h2_pal_http_request_is_canceled(exchange->request)) {
      return H2_PAL_ERR_CLOSED;
    }
  }
  return rc;
}

static h2_pal_result_t map_corehttp_status(h2_corehttp_exchange_t* exchange,
                                           HTTPStatus_t status) {
  switch (status) {
    case HTTPSuccess:
      return H2_PAL_OK;
    case HTTPInvalidParameter:
      return H2_PAL_ERR_INVALID_ARG;
    case HTTPInsufficientMemory:
      return H2_PAL_ERR_NO_SPACE;
    case HTTPNetworkError:
      return exchange->result == H2_PAL_OK ? H2_PAL_ERR_IO : exchange->result;
    default:
      return H2_PAL_ERR_FORMAT;
  }
}

static h2_pal_result_t add_request_headers(h2_corehttp_exchange_t* exchange,
                                           HTTPRequestHeaders_t* headers,
                                           bool forward_authorization) {
  HTTPStatus_t status =
      HTTPClient_AddHeader(headers, "Connection", sizeof("Connection") - 1u,
                           "close", sizeof("close") - 1u);
  if (status != HTTPSuccess) {
    return map_corehttp_status(exchange, status);
  }
  for (size_t index = 0u; index < exchange->request->header_count; ++index) {
    const h2_pal_http_header_t* header = &exchange->request->headers[index];
    if (!forward_authorization &&
        ascii_span_equal_ci(header->name.data, header->name.len,
                            "authorization")) {
      continue;
    }
    status = HTTPClient_AddHeader(headers, header->name.data, header->name.len,
                                  header->value.data, header->value.len);
    if (status != HTTPSuccess) {
      return map_corehttp_status(exchange, status);
    }
  }
  return H2_PAL_OK;
}

static h2_pal_result_t send_request(h2_corehttp_exchange_t* exchange,
                                    const h2_corehttp_url_t* url,
                                    bool forward_authorization) {
  const h2_pal_mem_api_t* allocator = exchange->provider->config.allocator;
  uint8_t* buffer = (uint8_t*)h2_pal_mem_alloc(
      allocator, exchange->provider->config.max_header_bytes);
  if (buffer == NULL) {
    return H2_PAL_ERR_NO_MEMORY;
  }
  HTTPRequestHeaders_t headers = {
      .pBuffer = buffer,
      .bufferLen = exchange->provider->config.max_header_bytes,
      .headersLen = 0u,
  };
  size_t method_len = 0u;
  const char* method = method_name(exchange->method, &method_len);
  HTTPRequestInfo_t info = {
      .pMethod = method,
      .methodLen = method_len,
      .pPath = url->path,
      .pathLen = url->path_len,
      .pHost = url->authority,
      .hostLen = url->authority_len,
      .reqFlags = 0u,
  };
  HTTPStatus_t status = HTTPClient_InitializeRequestHeaders(&headers, &info);
  h2_pal_result_t rc = map_corehttp_status(exchange, status);
  if (rc == H2_PAL_OK) {
    rc = add_request_headers(exchange, &headers, forward_authorization);
  }
  if (rc == H2_PAL_OK) {
    status =
        HTTPClient_SendHttpHeaders(&exchange->transport, corehttp_zero_time_ms,
                                   &headers, exchange->body_len, 0u);
    rc = map_corehttp_status(exchange, status);
  }
  h2_pal_mem_free(allocator, buffer);
  if (rc != H2_PAL_OK) {
    return rc;
  }

  size_t offset = 0u;
  while (offset < exchange->body_len) {
    size_t chunk_len = exchange->body_len - offset;
    if (chunk_len > (size_t)INT32_MAX) {
      chunk_len = (size_t)INT32_MAX;
    }
    status =
        HTTPClient_SendHttpData(&exchange->transport, corehttp_zero_time_ms,
                                exchange->body + offset, chunk_len);
    rc = map_corehttp_status(exchange, status);
    if (rc != H2_PAL_OK) {
      return rc;
    }
    offset += chunk_len;
  }
  return H2_PAL_OK;
}

static bool retryable_result(h2_pal_result_t rc) {
  return rc == H2_PAL_ERR_IO || rc == H2_PAL_ERR_TIMEOUT ||
         rc == H2_PAL_ERR_CLOSED || rc == H2_PAL_ERR_WOULD_BLOCK ||
         rc == H2_PAL_ERR_UNAVAILABLE;
}

static bool retryable_status(int status_code) {
  return status_code == 408 || status_code == 429 || status_code >= 500;
}

static bool redirect_status(int status_code) {
  return status_code == 301 || status_code == 302 || status_code == 303 ||
         status_code == 307 || status_code == 308;
}

static void free_response_body(h2_pal_http_response_t* response) {
  if (response != NULL && response->allocator != NULL &&
      response->body != NULL) {
    h2_pal_mem_free(response->allocator, response->body);
  }
  h2_pal_http_response_reset(response);
}

static h2_pal_result_t perform_attempt(
    h2_corehttp_t* provider, const h2_pal_http_request_t* request,
    h2_pal_http_response_t* response, const char* url_data, size_t url_len,
    h2_pal_http_method_t method, const uint8_t* body, size_t body_len,
    uint64_t deadline_ms, bool retry_available, bool redirect_available,
    bool forward_authorization, char** out_redirect, size_t* out_redirect_len,
    bool* out_cross_origin, bool* out_downgrade, bool* out_retry_forbidden) {
  *out_redirect = NULL;
  *out_redirect_len = 0u;
  *out_cross_origin = false;
  *out_downgrade = false;
  *out_retry_forbidden = false;
  if (h2_pal_http_request_is_canceled(request)) {
    return H2_PAL_ERR_CLOSED;
  }
  h2_corehttp_url_t url;
  h2_pal_result_t rc = h2_corehttp_parse_url(provider, url_data, url_len, &url);
  if (rc != H2_PAL_OK) {
    return rc;
  }

  h2_corehttp_exchange_t exchange;
  memset(&exchange, 0, sizeof(exchange));
  exchange.provider = provider;
  exchange.request = request;
  exchange.response = response;
  exchange.method = method;
  exchange.body = body;
  exchange.body_len = body_len;
  exchange.deadline_ms = deadline_ms;
  exchange.socket = -1;
  exchange.network.exchange = &exchange;
  exchange.transport.pNetworkContext = &exchange.network;
  exchange.transport.send = h2_corehttp_transport_send;
  exchange.transport.recv = h2_corehttp_transport_recv;
  exchange.result = H2_PAL_OK;
  exchange.retry_available = retry_available;
  exchange.redirect_available = redirect_available;

  rc = open_transport(&exchange, &url);
  H2_COREHTTP_TRACE_BEGIN(&exchange);
  if (rc == H2_PAL_OK) {
    exchange.stage = "send";
    rc = send_request(&exchange, &url, forward_authorization);
    H2_COREHTTP_TRACE_PHASE(&exchange, "send", rc);
  }
  if (rc == H2_PAL_OK) {
    exchange.stage = "receive";
    rc = h2_corehttp_receive_response(&exchange);
    H2_COREHTTP_TRACE_PHASE(&exchange, "receive", rc);
  }
  if (exchange.socket >= 0) {
    h2_pal_net_close(provider->config.net, exchange.socket);
    exchange.socket = -1;
  }

  if (rc == H2_PAL_OK && redirect_status(response->status_code) &&
      redirect_available) {
    exchange.stage = "redirect";
    if (!exchange.location_seen || exchange.location_len == 0u) {
      rc = H2_PAL_ERR_FORMAT;
    } else {
      rc = h2_corehttp_resolve_redirect(provider, &url, exchange.location,
                                        exchange.location_len, out_redirect,
                                        out_redirect_len);
      if (rc == H2_PAL_OK) {
        h2_corehttp_url_t redirect_url;
        rc = h2_corehttp_parse_url(provider, *out_redirect, *out_redirect_len,
                                   &redirect_url);
        if (rc == H2_PAL_OK) {
          *out_downgrade = url.secure && !redirect_url.secure;
          *out_cross_origin =
              url.secure != redirect_url.secure ||
              url.port != redirect_url.port ||
              !ascii_span_equal_ci(url.host, url.host_len, redirect_url.host);
          h2_corehttp_url_deinit(provider, &redirect_url);
        }
      }
    }
  }
  if (rc != H2_PAL_OK && provider->config.log != NULL) {
    char message[160];
    /* Log once per failed attempt, never per bounded I/O slice. The caller
     * logs the safe request identity; no URL or body is exposed here. */
    (void)snprintf(message, sizeof(message),
                   "stage=%s pal_rc=%d exchange_rc=%d status=%d body_len=%zu",
                   exchange.stage, rc, exchange.result, response->status_code,
                   response->body_len);
    (void)h2_pal_log_write(provider->config.log, H2_PAL_LOG_ERROR, "corehttp",
                           message);
  }
  *out_retry_forbidden = exchange.body_delivered || exchange.callback_failed;
  h2_pal_mem_free(provider->config.allocator, exchange.header_name);
  h2_pal_mem_free(provider->config.allocator, exchange.header_value);
  h2_pal_mem_free(provider->config.allocator, exchange.location);
  h2_corehttp_url_deinit(provider, &url);
  return rc;
}

static int corehttp_request(void* user, const h2_pal_http_request_t* request,
                            h2_pal_http_response_t* out_response) {
  h2_corehttp_t* provider = (h2_corehttp_t*)user;
  h2_pal_result_t rc = validate_request(request);
  if (provider == NULL || out_response == NULL || rc != H2_PAL_OK) {
    return provider == NULL || out_response == NULL ? H2_PAL_ERR_INVALID_ARG
                                                    : rc;
  }
  /* Keep scratch ownership local to this request, including redirects and
   * retries; concurrent requests must not change the shared provider. */
  h2_corehttp_t request_provider = *provider;
  if (request->allocator != NULL) {
    request_provider.config.allocator = request->allocator;
  }
  provider = &request_provider;
  h2_pal_http_response_reset(out_response);
  uint64_t start_ms = 0u;
  rc = h2_pal_time_get_monotonic_ms(provider->config.time, &start_ms);
  if (rc != H2_PAL_OK) {
    return rc;
  }
  uint32_t timeout_ms = request->timeout_ms > 0
                            ? (uint32_t)request->timeout_ms
                            : provider->config.default_timeout_ms;
  uint64_t deadline_ms = h2_pal_time_deadline_ms(start_ms, timeout_ms);

  const char* url_data = request->url.data;
  size_t url_len = request->url.len;
  char* owned_url = NULL;
  h2_pal_http_method_t method = request->method;
  const uint8_t* body = request->body;
  size_t body_len = request->body_len;
  uint32_t retries_left =
      request->retry_count > 0 ? (uint32_t)request->retry_count : 0u;
  uint32_t redirects = 0u;
  bool forward_authorization = true;

  for (;;) {
    char* redirect = NULL;
    size_t redirect_len = 0u;
    bool cross_origin = false;
    bool downgrade = false;
    bool retry_forbidden = false;
    rc = perform_attempt(provider, request, out_response, url_data, url_len,
                         method, body, body_len, deadline_ms, retries_left > 0u,
                         redirects < provider->config.max_redirects,
                         forward_authorization, &redirect, &redirect_len,
                         &cross_origin, &downgrade, &retry_forbidden);
    if (rc != H2_PAL_OK) {
      h2_pal_mem_free(provider->config.allocator, redirect);
      if (retries_left > 0u && !retry_forbidden &&
          !h2_pal_http_request_is_canceled(request) && retryable_result(rc)) {
        retries_left -= 1u;
        free_response_body(out_response);
        continue;
      }
      free_response_body(out_response);
      h2_pal_mem_free(provider->config.allocator, owned_url);
      return rc;
    }

    if (redirect != NULL) {
      if (downgrade) {
        h2_pal_mem_free(provider->config.allocator, redirect);
        free_response_body(out_response);
        h2_pal_mem_free(provider->config.allocator, owned_url);
        return H2_PAL_ERR_TLS_VERIFY;
      }
      redirects += 1u;
      if (cross_origin) {
        forward_authorization = false;
      }
      if (out_response->status_code == 303 ||
          ((out_response->status_code == 301 ||
            out_response->status_code == 302) &&
           method == H2_PAL_HTTP_POST)) {
        method = H2_PAL_HTTP_GET;
        body = NULL;
        body_len = 0u;
      }
      free_response_body(out_response);
      h2_pal_mem_free(provider->config.allocator, owned_url);
      owned_url = redirect;
      url_data = owned_url;
      url_len = redirect_len;
      continue;
    }

    if (retryable_status(out_response->status_code) && retries_left > 0u &&
        !retry_forbidden) {
      retries_left -= 1u;
      free_response_body(out_response);
      continue;
    }
    h2_pal_mem_free(provider->config.allocator, owned_url);
    return H2_PAL_OK;
  }
}

static void corehttp_response_free(void* user,
                                   h2_pal_http_response_t* response) {
  (void)user;
  free_response_body(response);
}

static const h2_pal_http_vtable_t s_corehttp_vtable = {
    .request = corehttp_request,
    .response_free = corehttp_response_free,
};

h2_pal_result_t h2_corehttp_create(const h2_corehttp_config_t* config,
                                   h2_corehttp_t** out_http,
                                   h2_pal_http_api_t* out_api) {
  if (out_http == NULL || out_api == NULL) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  *out_http = NULL;
  memset(out_api, 0, sizeof(*out_api));
  if (config == NULL || config->allocator == NULL || config->net == NULL ||
      config->time == NULL ||
      ((config->root_ca_pem == NULL) != (config->root_ca_pem_len == 0u)) ||
      (uint32_t)config->tls_verify >
          (uint32_t)H2_PAL_NET_TLS_VERIFY_INSECURE_TEST_ONLY) {
    return H2_PAL_ERR_INVALID_ARG;
  }
  h2_corehttp_t* provider =
      (h2_corehttp_t*)h2_pal_mem_alloc(config->allocator, sizeof(*provider));
  if (provider == NULL) {
    return H2_PAL_ERR_NO_MEMORY;
  }
  memset(provider, 0, sizeof(*provider));
  provider->config = *config;
  if (provider->config.max_header_bytes == 0u) {
    provider->config.max_header_bytes = H2_COREHTTP_DEFAULT_HEADER_BYTES;
  }
  if (provider->config.max_redirects == 0u) {
    provider->config.max_redirects = H2_COREHTTP_DEFAULT_REDIRECTS;
  }
  if (provider->config.default_timeout_ms == 0u) {
    provider->config.default_timeout_ms = H2_COREHTTP_DEFAULT_TIMEOUT_MS;
  }
  if (provider->config.default_connect_timeout_ms == 0u) {
    provider->config.default_connect_timeout_ms =
        H2_COREHTTP_DEFAULT_CONNECT_TIMEOUT_MS;
  }
  if (provider->config.io_slice_ms == 0u) {
    provider->config.io_slice_ms = H2_COREHTTP_DEFAULT_IO_SLICE_MS;
  }
  if (provider->config.tls_verify == H2_PAL_NET_TLS_VERIFY_DEFAULT) {
    provider->config.tls_verify = H2_PAL_NET_TLS_VERIFY_REQUIRED;
  }
  if (config->root_ca_pem_len > 0u) {
    provider->root_ca_pem =
        (uint8_t*)h2_pal_mem_alloc(config->allocator, config->root_ca_pem_len);
    if (provider->root_ca_pem == NULL) {
      h2_pal_mem_free(config->allocator, provider);
      return H2_PAL_ERR_NO_MEMORY;
    }
    memcpy(provider->root_ca_pem, config->root_ca_pem, config->root_ca_pem_len);
    provider->config.root_ca_pem = provider->root_ca_pem;
  }
  provider->api.user = provider;
  provider->api.vtable = &s_corehttp_vtable;
  *out_http = provider;
  *out_api = provider->api;
  return H2_PAL_OK;
}

void h2_corehttp_destroy(h2_corehttp_t* http) {
  if (http == NULL) {
    return;
  }
  const h2_pal_mem_api_t* allocator = http->config.allocator;
  h2_pal_mem_free(allocator, http->root_ca_pem);
  h2_pal_mem_free(allocator, http);
}
