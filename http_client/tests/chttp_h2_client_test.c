#include "chttp_h2_proto.h"
#include "chttp_cnet_retained.h"
#include "chttp_tls_test_material.h"
#include "tinytest.h"

#include <http_client/http.h>
#include <http_server/http.h>
#include <core/clock.h>
#include <threads/threads.h>

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
  #include <winsock2.h>
  #include <ws2tcpip.h>
typedef SOCKET chttp_h2_test_socket;
  #define CHTTP_H2_TEST_INVALID_SOCKET INVALID_SOCKET
#else
  #include <errno.h>
  #include <netinet/in.h>
  #include <sys/socket.h>
  #include <sys/select.h>
  #include <sys/time.h>
  #include <unistd.h>
typedef int chttp_h2_test_socket;
  #define CHTTP_H2_TEST_INVALID_SOCKET (-1)
#endif

enum { CHTTP_H2_TEST_TIMEOUT_MS = 5000 };
enum { CHTTP_H2_TEST_DEADLINE_MS = 20 };
enum { CHTTP_H2_TEST_PACE_MS = 320, CHTTP_H2_TEST_IDLE_MS = 800 };

typedef struct chttp_h2_test_server {
  chttp_h2_test_socket listener;
  chttp_h2_proto *protocol;
  char path[64];
  char paths[4][64];
  size_t expected_requests;
  size_t goaway_responses;
  int refuse_first_stream;
  const char *expected_upload;
  int32_t upload_stream;
  int unprocessed_goaway;
  int partial_then_refuse;
  int partial_wire_response;
  int drop_first_response;
  const char *stall_path;
  const char *paced_path;
  chttp_h2_test_socket accepted_socket;
  uint32_t goaway_error;
  bool goaway_last_current;
  size_t refuse_responses;
  size_t received_body_bytes;
  size_t request_count;
  size_t accepted_connections;
  int empty_responses;
  int oversize_first_response;
  int invalid_content_length;
  int invalid_header_name;
  int invalid_first_header;
  int invalid_trailers;
  int parse_until_close;
  int received_goaway;
  int status;
} chttp_h2_test_server;

typedef struct chttp_h2_test_completion {
  size_t count;
  int statuses[4];
  const char *stages[4];
  unsigned int response_statuses[4];
  char bodies[4][16];
} chttp_h2_test_completion;

typedef struct chttp_h2_tls_server {
  cnet_client network;
  cnet_client_config network_config;
  cnet_listener listener;
  cnet_tls_server tls;
  cnet_connection connection;
  chttp_h2_proto *protocol;
  int status;
  int connected;
  int response_submitted;
  int send_active;
  int terminal;
} chttp_h2_tls_server;

typedef struct chttp_h2_pool_server {
  chttp_h2_test_socket listener;
  atomic_int first_settings_acked;
  char paths[2][64];
  size_t request_count;
  size_t accepted_connections;
  int status;
} chttp_h2_pool_server;

typedef struct chttp_h2_pool_peer {
  chttp_h2_pool_server *server;
  chttp_h2_test_socket socket_value;
  chttp_h2_proto *protocol;
  int32_t stream_id;
  size_t index;
} chttp_h2_pool_peer;

static native_io_backend_kind chttp_h2_test_backend(void) {
#if defined(_WIN32)
  return NATIVE_IO_BACKEND_IOCP;
#elif defined(__linux__)
  return NATIVE_IO_BACKEND_EPOLL;
#else
  return NATIVE_IO_BACKEND_KQUEUE;
#endif
}

static chttp_client_config chttp_h2_test_config(void) {
  const chttp_client_config config = {.network = {.backend = chttp_h2_test_backend(),
                                                  .connection_capacity = 4u,
                                                  .command_capacity = 16u,
                                                  .request_capacity = 8u,
                                                  .completion_batch_capacity = 4u,
                                                  .event_capacity = 16u,
                                                  .max_send_bytes = 64u * 1024u,
                                                  .receive_buffer_bytes = 4096u,
                                                  .connect_timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS,
                                                  .read_timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS,
                                                  .write_timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS},
                                      .request_capacity = 4u,
                                      .max_start_line_bytes = 256u,
                                      .max_header_count = 16u,
                                      .max_header_bytes = 4096u,
                                      .max_request_body_bytes = 4096u,
                                      .max_response_body_bytes = 4096u,
                                      .max_informational_responses = 2u,
                                      .h2_input_buffer_bytes = 64u * 1024u,
                                      .h2_hpack_dynamic_table_bytes = 2048u,
                                      .h2_max_settings_count = 16u};
  return config;
}

static int chttp_h2_test_source_read(void *user, void *buffer, size_t capacity, size_t *out_size) {
  (void)user;
  (void)buffer;
  (void)capacity;
  if (out_size == NULL) return SALTS_EINVAL;
  *out_size = 0u;
  return SALTS_OK;
}

static void chttp_h2_test_close_socket(chttp_h2_test_socket socket_value) {
  if (socket_value == CHTTP_H2_TEST_INVALID_SOCKET) return;
#if defined(_WIN32)
  (void)closesocket(socket_value);
#else
  (void)close(socket_value);
#endif
}

/* sockaddr_in.sin_addr is stored in network byte order. Copy the wire
 * octets explicitly: Linux CI caught h2c test listeners binding 1.0.0.127
 * instead of 127.0.0.1 after platform endian/header interactions.
 * This is a test-only loopback address and does not alter CNet behavior. */
static void chttp_h2_test_set_loopback(struct sockaddr_in *address) {
  static const unsigned char k_loopback_ipv4[4] = {127u, 0u, 0u, 1u};
  if (address != NULL)
    memcpy(&address->sin_addr, k_loopback_ipv4, sizeof(k_loopback_ipv4));
}

/* Ports in sockaddr are two on-the-wire octets. Decode/encode them
 * explicitly for this raw test peer so its URI, acceptor and direct peer
 * agree independently of libc conversion macros or host endianness. */
static uint16_t chttp_h2_test_port_from_wire(const struct sockaddr_in *address) {
  unsigned char bytes[2];
  memcpy(bytes, &address->sin_port, sizeof(bytes));
  return (uint16_t)(((uint16_t)bytes[0] << 8u) | (uint16_t)bytes[1]);
}

static void chttp_h2_test_port_to_wire(struct sockaddr_in *address, uint16_t port) {
  const unsigned char bytes[2] = {(unsigned char)(port >> 8u),
                                  (unsigned char)(port & 0xffu)};
  memcpy(&address->sin_port, bytes, sizeof(bytes));
}

static int chttp_h2_test_listener(chttp_h2_test_socket *out_listener, uint16_t *out_port) {
  struct sockaddr_in address;
#if defined(_WIN32)
  int length = (int)sizeof(address);
#else
  socklen_t length = (socklen_t)sizeof(address);
#endif
  if (out_listener == NULL || out_port == NULL) return SALTS_EINVAL;
  *out_listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (*out_listener == CHTTP_H2_TEST_INVALID_SOCKET) return SALTS_EIO;
  memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  chttp_h2_test_set_loopback(&address);
  if (bind(*out_listener, (const struct sockaddr *)&address, (int)sizeof(address)) != 0 ||
      getsockname(*out_listener, (struct sockaddr *)&address, &length) != 0 ||
      listen(*out_listener, 2) != 0) {
    chttp_h2_test_close_socket(*out_listener);
    *out_listener = CHTTP_H2_TEST_INVALID_SOCKET;
    return SALTS_EIO;
  }
  *out_port = chttp_h2_test_port_from_wire(&address);
  return SALTS_OK;
}

static chttp_h2_test_socket chttp_h2_test_connect_port(uint16_t port) {
  struct sockaddr_in address;
  chttp_h2_test_socket socket_value = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (socket_value == CHTTP_H2_TEST_INVALID_SOCKET) return socket_value;
  memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  chttp_h2_test_set_loopback(&address);
  chttp_h2_test_port_to_wire(&address, port);
  if (connect(socket_value, (const struct sockaddr *)&address, (int)sizeof(address)) != 0) {
    chttp_h2_test_close_socket(socket_value);
    return CHTTP_H2_TEST_INVALID_SOCKET;
  }
  return socket_value;
}

static int chttp_h2_test_set_timeout(chttp_h2_test_socket socket_value) {
#if defined(_WIN32)
  const DWORD timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS;
  return setsockopt(socket_value, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout_ms,
                    (int)sizeof(timeout_ms)) == 0
             ? SALTS_OK
             : SALTS_EIO;
#else
  const struct timeval timeout = {CHTTP_H2_TEST_TIMEOUT_MS / 1000,
                                  (CHTTP_H2_TEST_TIMEOUT_MS % 1000) * 1000};
  return setsockopt(socket_value, SOL_SOCKET, SO_RCVTIMEO, &timeout, (socklen_t)sizeof(timeout)) ==
                 0
             ? SALTS_OK
             : SALTS_EIO;
#endif
}

static int chttp_h2_test_send_all(chttp_h2_test_socket socket_value, const void *data,
                                  size_t size) {
#if defined(_WIN32)
  const int flags = 0;
#else
  const int flags = MSG_NOSIGNAL;
#endif
  size_t offset = 0u;
  while (offset < size) {
    const int sent = send(socket_value, (const char *)data + offset, (int)(size - offset), flags);
    if (sent <= 0) return SALTS_EIO;
    offset += (size_t)sent;
  }
  return SALTS_OK;
}

static int chttp_h2_test_on_begin(void *user, int32_t stream_id) {
  chttp_h2_test_server *server = (chttp_h2_test_server *)user;
  (void)stream_id;
  server->path[0] = '\0';
  return 0;
}

static int chttp_h2_test_on_header(void *user, int32_t stream_id, const char *name,
                                   size_t name_size, const char *value, size_t value_size) {
  chttp_h2_test_server *server = (chttp_h2_test_server *)user;
  (void)stream_id;
  if (name_size == sizeof(":path") - 1u && memcmp(name, ":path", name_size) == 0 &&
      value_size < sizeof(server->path)) {
    memcpy(server->path, value, value_size);
    server->path[value_size] = '\0';
  }
  return 0;
}

static void chttp_h2_test_flush(chttp_h2_test_server *server, chttp_h2_test_socket accepted);

static int chttp_h2_test_on_end(void *user, int32_t stream_id, int end_stream) {
  static const chttp_h2_hpack_header response_headers[] = {
      {":status", sizeof(":status") - 1u, "200", sizeof("200") - 1u},
      {"content-length", sizeof("content-length") - 1u, "2", sizeof("2") - 1u},
      {"x-protocol", sizeof("x-protocol") - 1u, "h2", sizeof("h2") - 1u}};
  static const chttp_h2_hpack_header empty_response_headers[] = {
      {":status", sizeof(":status") - 1u, "200", sizeof("200") - 1u},
      {"content-length", sizeof("content-length") - 1u, "0", sizeof("0") - 1u},
      {"x-protocol", sizeof("x-protocol") - 1u, "h2", sizeof("h2") - 1u}};
  static const chttp_h2_hpack_header invalid_length_headers[] = {
      {":status", sizeof(":status") - 1u, "200", sizeof("200") - 1u},
      {"content-length", sizeof("content-length") - 1u, "3", sizeof("3") - 1u},
      {"x-protocol", sizeof("x-protocol") - 1u, "h2", sizeof("h2") - 1u}};
  static const chttp_h2_hpack_header invalid_name_headers[] = {
      {":status", sizeof(":status") - 1u, "200", sizeof("200") - 1u},
      {"content-length", sizeof("content-length") - 1u, "2", sizeof("2") - 1u},
      {"bad:name", sizeof("bad:name") - 1u, "h2", sizeof("h2") - 1u}};
  static const uint8_t body[] = {'o', 'k'};
  static const chttp_h2_hpack_header trailer_headers[] = {
      {"x-trailer", sizeof("x-trailer") - 1u, "late", sizeof("late") - 1u}};
  chttp_h2_test_server *server = (chttp_h2_test_server *)user;
  (void)end_stream;
  const size_t request_index = server->request_count;
  const int empty_response =
      server->empty_responses || (server->oversize_first_response && request_index != 0u);
  const int invalid_header_response =
      server->invalid_header_name || (server->invalid_first_header && request_index == 0u);
  if (request_index < sizeof(server->paths) / sizeof(server->paths[0]))
    memcpy(server->paths[request_index], server->path, sizeof(server->path));
  ++server->request_count;
  if (server->stall_path != NULL && strcmp(server->path, server->stall_path) == 0) return 0;
  if (server->paced_path != NULL && strcmp(server->path, server->paced_path) == 0) {
    static const chttp_h2_hpack_header headers[] = {{":status",7,"200",3},{"content-length",14,"4",1}};
    static const uint8_t paced[] = {'o','k','a','y'};
    if (chttp_h2_proto_submit_headers(server->protocol, stream_id, headers, 2u, 0) != 0) return -1;
    for (unsigned i = 0; i < 4u; ++i) {
      if (i != 0u) sleep_ms(CHTTP_H2_TEST_PACE_MS);
      if (chttp_h2_proto_submit_data(server->protocol, stream_id, paced+i, 1u, i==3u) != 0) return -1;
      chttp_h2_test_flush(server, server->accepted_socket);
      if (server->status != SALTS_OK) return -1;
    }
    return 0;
  }
  if (request_index == 0u && server->drop_first_response) return 0;
  if (server->partial_wire_response) return 0;
  if (request_index == 0u && server->partial_then_refuse) {
    if (chttp_h2_proto_submit_headers(server->protocol, stream_id, response_headers,
        sizeof(response_headers) / sizeof(response_headers[0]), 0) != 0) return -1;
    return chttp_h2_proto_submit_rst_stream(server->protocol, stream_id,
                                           CHTTP_H2_ERR_REFUSED_STREAM);
  }
  if (server->refuse_responses != 0u) {
    --server->refuse_responses;
    return chttp_h2_proto_submit_rst_stream(server->protocol, stream_id,
                                           CHTTP_H2_ERR_REFUSED_STREAM);
  }
  if (request_index == 0u && server->refuse_first_stream)
    return chttp_h2_proto_submit_rst_stream(server->protocol, stream_id,
                                           CHTTP_H2_ERR_REFUSED_STREAM);
  if (server->expected_upload != NULL) {
    server->upload_stream = stream_id;
    return 0;
  }
  if (request_index == 0u && server->unprocessed_goaway)
    return chttp_h2_proto_submit_goaway(server->protocol,
        server->goaway_last_current ? (uint32_t)stream_id : 0u, server->goaway_error);
  if (server->invalid_trailers) {
    if (chttp_h2_proto_submit_headers(server->protocol, stream_id, response_headers,
                                      sizeof(response_headers) / sizeof(response_headers[0]),
                                      0) != 0 ||
        chttp_h2_proto_submit_headers(server->protocol, stream_id, trailer_headers,
                                      sizeof(trailer_headers) / sizeof(trailer_headers[0]),
                                      0) != 0 ||
        chttp_h2_proto_submit_data(server->protocol, stream_id, body, sizeof(body), 1) != 0)
      return -1;
    return 0;
  }
  if (chttp_h2_proto_submit_response(
          server->protocol, stream_id,
          empty_response
              ? empty_response_headers
              : (server->invalid_content_length
                     ? invalid_length_headers
                     : (invalid_header_response ? invalid_name_headers : response_headers)),
          sizeof(response_headers) / sizeof(response_headers[0]), empty_response ? NULL : body,
          empty_response ? 0u : sizeof(body)) != 0)
    return -1;
  if (server->goaway_responses != 0u) {
    --server->goaway_responses;
    if (chttp_h2_proto_submit_goaway(server->protocol, (uint32_t)stream_id,
                                     CHTTP_H2_ERR_NO_ERROR) != 0)
      return -1;
  }
  return 0;
}

static void chttp_h2_test_on_goaway(void *user, uint32_t last_stream_id, uint32_t error_code) {
  chttp_h2_test_server *server = (chttp_h2_test_server *)user;
  (void)last_stream_id;
  (void)error_code;
  ++server->received_goaway;
}

static int chttp_h2_test_on_data(void *user, int32_t stream_id,
    const uint8_t *data, size_t size) {
  chttp_h2_test_server *server = user;
  if (size > SIZE_MAX - server->received_body_bytes) return -1;
  server->received_body_bytes += size;
  if (stream_id == server->upload_stream && size != 0u) {
    if (size > strlen(server->expected_upload) || memcmp(data, server->expected_upload, size) != 0)
      return -1;
    server->expected_upload += size;
    if (*server->expected_upload == '\0') {
      static const chttp_h2_hpack_header ok = {":status", 7u, "200", 3u};
      return chttp_h2_proto_submit_response(server->protocol, stream_id, &ok, 1u, NULL, 0u);
    }
  }
  return 0;
}

static void chttp_h2_test_flush(chttp_h2_test_server *server, chttp_h2_test_socket accepted) {
  while (server->status == SALTS_OK && chttp_h2_proto_want_write(server->protocol)) {
    const uint8_t *wire = NULL;
    const ptrdiff_t wire_size = chttp_h2_proto_send(server->protocol, &wire);
    if (wire_size <= 0 || chttp_h2_test_send_all(accepted, wire, (size_t)wire_size) != SALTS_OK)
      server->status = SALTS_EIO;
  }
}

static int chttp_h2_pool_on_begin(void *user, int32_t stream_id) {
  chttp_h2_pool_peer *peer = (chttp_h2_pool_peer *)user;
  (void)stream_id;
  if (peer == NULL || peer->server == NULL || peer->index >= 2u) return -1;
  peer->server->paths[peer->index][0] = '\0';
  return 0;
}

static int chttp_h2_pool_on_header(void *user, int32_t stream_id, const char *name,
                                   size_t name_size, const char *value, size_t value_size) {
  chttp_h2_pool_peer *peer = (chttp_h2_pool_peer *)user;
  (void)stream_id;
  if (peer == NULL || peer->server == NULL || peer->index >= 2u) return -1;
  if (name_size == sizeof(":path") - 1u && memcmp(name, ":path", name_size) == 0 &&
      value_size < sizeof(peer->server->paths[peer->index])) {
    memcpy(peer->server->paths[peer->index], value, value_size);
    peer->server->paths[peer->index][value_size] = '\0';
  }
  return 0;
}

static int chttp_h2_pool_on_end(void *user, int32_t stream_id, int end_stream) {
  chttp_h2_pool_peer *peer = (chttp_h2_pool_peer *)user;
  (void)end_stream;
  if (peer == NULL || peer->server == NULL || peer->stream_id != 0) return -1;
  peer->stream_id = stream_id;
  ++peer->server->request_count;
  return 0;
}

static int chttp_h2_pool_flush(chttp_h2_pool_peer *peer) {
  while (chttp_h2_proto_want_write(peer->protocol)) {
    const uint8_t *wire = NULL;
    const ptrdiff_t wire_size = chttp_h2_proto_send(peer->protocol, &wire);
    if (wire_size <= 0 ||
        chttp_h2_test_send_all(peer->socket_value, wire, (size_t)wire_size) != SALTS_OK)
      return SALTS_EIO;
  }
  return SALTS_OK;
}

static int chttp_h2_pool_peer_open(chttp_h2_pool_server *server, chttp_h2_pool_peer *peer,
                                   size_t index) {
  chttp_h2_proto_callbacks callbacks = {0};
  peer->server = server;
  peer->index = index;
  peer->socket_value = accept(server->listener, NULL, NULL);
  if (peer->socket_value == CHTTP_H2_TEST_INVALID_SOCKET) return SALTS_EIO;
  ++server->accepted_connections;
  if (chttp_h2_test_set_timeout(peer->socket_value) != SALTS_OK) return SALTS_EIO;
  callbacks.user_data = peer;
  callbacks.on_begin_headers = chttp_h2_pool_on_begin;
  callbacks.on_header = chttp_h2_pool_on_header;
  callbacks.on_end_headers = chttp_h2_pool_on_end;
  peer->protocol = chttp_h2_proto_create(CHTTP_H2_PROTO_SERVER, NULL, &callbacks);
  if (peer->protocol == NULL) return SALTS_ENOMEM;
  if (chttp_h2_proto_set_local_settings(peer->protocol, 4096u, 0u, 1u, 65535u, 16384u,
                                        64u * 1024u) != 0)
    return SALTS_EPROTO;
  return SALTS_OK;
}

static int chttp_h2_pool_read_until(chttp_h2_pool_peer *peer, int wait_for_settings_ack) {
  unsigned char input[4096];
  while (peer->stream_id == 0 ||
         (wait_for_settings_ack && !chttp_h2_proto_settings_acked(peer->protocol))) {
    const int received = recv(peer->socket_value, (char *)input, (int)sizeof(input), 0);
    if (received <= 0 || chttp_h2_proto_recv(peer->protocol, input, (size_t)received) != received)
      return SALTS_EPROTO;
    if (chttp_h2_pool_flush(peer) != SALTS_OK) return SALTS_EIO;
  }
  return SALTS_OK;
}

static int chttp_h2_pool_respond(chttp_h2_pool_peer *peer) {
  static const chttp_h2_hpack_header response_headers[] = {
      {":status", sizeof(":status") - 1u, "200", sizeof("200") - 1u},
      {"content-length", sizeof("content-length") - 1u, "2", sizeof("2") - 1u}};
  static const uint8_t body[] = {'o', 'k'};
  if (chttp_h2_proto_submit_response(peer->protocol, peer->stream_id, response_headers,
                                     sizeof(response_headers) / sizeof(response_headers[0]), body,
                                     sizeof(body)) != 0)
    return SALTS_EPROTO;
  return chttp_h2_pool_flush(peer);
}

static void chttp_h2_pool_server_run(void *user) {
  chttp_h2_pool_server *server = (chttp_h2_pool_server *)user;
  chttp_h2_pool_peer peers[2] = {{0}};
  size_t index;
  if (server == NULL) return;
  peers[0].socket_value = CHTTP_H2_TEST_INVALID_SOCKET;
  peers[1].socket_value = CHTTP_H2_TEST_INVALID_SOCKET;
  server->status = chttp_h2_pool_peer_open(server, &peers[0], 0u);
  if (server->status == SALTS_OK) server->status = chttp_h2_pool_read_until(&peers[0], 1);
  if (server->status == SALTS_OK)
    atomic_store_explicit(&server->first_settings_acked, 1, memory_order_release);
  if (server->status == SALTS_OK) server->status = chttp_h2_pool_peer_open(server, &peers[1], 1u);
  if (server->status == SALTS_OK) server->status = chttp_h2_pool_read_until(&peers[1], 0);
  if (server->status == SALTS_OK) server->status = chttp_h2_pool_respond(&peers[1]);
  if (server->status == SALTS_OK) server->status = chttp_h2_pool_respond(&peers[0]);
  for (index = 0u; index < 2u; ++index) {
    chttp_h2_proto_destroy(peers[index].protocol);
    chttp_h2_test_close_socket(peers[index].socket_value);
  }
}

/* Keep native transport errors distinct from HTTP/2 frame rejection. These
 * diagnostics run only on failure in the existing real-socket test peer. */
static int chttp_h2_test_report_receive_failure(const chttp_h2_test_server *server,
                                                 const char *stage) {
#if defined(_WIN32)
  const int native_error = WSAGetLastError();
#else
  const int native_error = errno;
#endif
  fprintf(stderr, "H2 test peer %s: recv failed (native=%d, GOAWAY=%d, requests=%zu)\n",
          stage, native_error, server->received_goaway, server->request_count);
  return SALTS_EIO;
}

static int chttp_h2_test_report_protocol_failure(const chttp_h2_test_server *server,
    const char *stage, int received, ptrdiff_t consumed) {
  fprintf(stderr, "H2 test peer %s: parser consumed %td of %d bytes (GOAWAY=%d, requests=%zu)\n",
          stage, consumed, received, server->received_goaway, server->request_count);
  return SALTS_EPROTO;
}

static void chttp_h2_test_serve_one(chttp_h2_test_server *server, size_t target_request_count,
                                    int wait_for_peer_close) {
  chttp_h2_proto_callbacks callbacks = {0};
  chttp_h2_test_socket accepted = CHTTP_H2_TEST_INVALID_SOCKET;
  unsigned char input[4096];
  accepted = accept(server->listener, NULL, NULL);
  if (accepted == CHTTP_H2_TEST_INVALID_SOCKET) {
    server->status = SALTS_EIO;
    return;
  }
  ++server->accepted_connections;
  server->accepted_socket = accepted;
  server->status = chttp_h2_test_set_timeout(accepted);
  callbacks.user_data = server;
  callbacks.on_begin_headers = chttp_h2_test_on_begin;
  callbacks.on_header = chttp_h2_test_on_header;
  callbacks.on_end_headers = chttp_h2_test_on_end;
  callbacks.on_goaway = chttp_h2_test_on_goaway;
  callbacks.on_data = chttp_h2_test_on_data;
  server->protocol = chttp_h2_proto_create(CHTTP_H2_PROTO_SERVER, NULL, &callbacks);
  if (server->status == SALTS_OK && server->protocol == NULL) server->status = SALTS_ENOMEM;
  while (server->status == SALTS_OK && (server->request_count < target_request_count ||
      ((server->partial_wire_response || (server->drop_first_response &&
          server->request_count == 1u)) && (server->received_body_bytes < 3u ||
          !chttp_h2_proto_settings_acked(server->protocol))))) {
    const int received = recv(accepted, (char *)input, (int)sizeof(input), 0);
    if (received <= 0) {
      server->status = received == 0 ? SALTS_EPROTO :
          chttp_h2_test_report_receive_failure(server, "request");
      break;
    }
    const ptrdiff_t consumed = chttp_h2_proto_recv(server->protocol, input, (size_t)received);
    if (consumed != received) {
      server->status = chttp_h2_test_report_protocol_failure(server, "request", received, consumed);
      break;
    }
    chttp_h2_test_flush(server, accepted);
  }
  chttp_h2_test_flush(server, accepted);
  if (server->status == SALTS_OK && server->partial_wire_response) {
    static const uint8_t prefix[] = {0u, 0u, 1u, 1u};
    server->status = chttp_h2_test_send_all(accepted, prefix, sizeof(prefix));
  }
  while (server->status == SALTS_OK && wait_for_peer_close) {
    const int received = recv(accepted, (char *)input, (int)sizeof(input), 0);
    if (received == 0) break;
    if (received < 0) {
      server->status = chttp_h2_test_report_receive_failure(server, "peer-close");
      break;
    }
    if (server->parse_until_close) {
      const ptrdiff_t consumed = chttp_h2_proto_recv(server->protocol, input, (size_t)received);
      if (consumed != received) {
        server->status = chttp_h2_test_report_protocol_failure(server, "peer-close", received, consumed);
        break;
      }
      chttp_h2_test_flush(server, accepted);
    }
  }
  chttp_h2_proto_destroy(server->protocol);
  server->protocol = NULL;
  chttp_h2_test_close_socket(accepted);
}

static void chttp_h2_test_serve(void *user) {
  chttp_h2_test_server *server = (chttp_h2_test_server *)user;
  if (server == NULL) return;
  chttp_h2_test_serve_one(server, server->expected_requests, 0);
}

static void chttp_h2_test_serve_goaway(void *user) {
  chttp_h2_test_server *server = (chttp_h2_test_server *)user;
  if (server == NULL) return;
  chttp_h2_test_serve_one(server, 1u, 1);
  if (server->status == SALTS_OK) chttp_h2_test_serve_one(server, 2u, 0);
}

static void chttp_h2_test_serve_transport_loss(void *user) {
  chttp_h2_test_server *server = user;
  chttp_h2_test_serve_one(server, 1u, 0);
  if (server->status == SALTS_OK) chttp_h2_test_serve_one(server, 2u, 0);
}

static void chttp_h2_test_serve_until_client_goaway(void *user) {
  chttp_h2_test_server *server = (chttp_h2_test_server *)user;
  if (server == NULL) return;
  chttp_h2_test_serve_one(server, 1u, 1);
}

static void chttp_h1_test_serve_keep_alive_until_close(void *user) {
  static const char response[] =
      "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n";
  chttp_h2_test_server *server = (chttp_h2_test_server *)user;
  chttp_h2_test_socket accepted = CHTTP_H2_TEST_INVALID_SOCKET;
  char input[4096];
  size_t used = 0u;
  if (server == NULL) return;
  input[0] = '\0';
  accepted = accept(server->listener, NULL, NULL);
  if (accepted == CHTTP_H2_TEST_INVALID_SOCKET) {
    server->status = SALTS_EIO;
    return;
  }
  ++server->accepted_connections;
  server->status = chttp_h2_test_set_timeout(accepted);
  while (server->status == SALTS_OK && strstr(input, "\r\n\r\n") == NULL) {
    const int received = recv(accepted, input + used, (int)(sizeof(input) - used - 1u), 0);
    if (received <= 0) {
      server->status = SALTS_EPROTO;
      break;
    }
    used += (size_t)received;
    input[used] = '\0';
    if (used == sizeof(input) - 1u && strstr(input, "\r\n\r\n") == NULL)
      server->status = SALTS_EMSGSIZE;
  }
  if (server->status == SALTS_OK)
    server->status =
        chttp_h2_test_send_all(accepted, (const uint8_t *)response, sizeof(response) - 1u);
  while (server->status == SALTS_OK) {
    const int received = recv(accepted, input, (int)sizeof(input), 0);
    if (received == 0) break;
    if (received < 0) server->status = SALTS_EPROTO;
  }
  chttp_h2_test_close_socket(accepted);
}

static void chttp_h2_test_serve_after_timeout(void *user) {
  chttp_h2_test_server *server = (chttp_h2_test_server *)user;
  chttp_h2_test_socket accepted = CHTTP_H2_TEST_INVALID_SOCKET;
  unsigned char input[4096];
  if (server == NULL) return;
  accepted = accept(server->listener, NULL, NULL);
  if (accepted == CHTTP_H2_TEST_INVALID_SOCKET) {
    server->status = SALTS_EIO;
    return;
  }
  ++server->accepted_connections;
  server->status = chttp_h2_test_set_timeout(accepted);
  while (server->status == SALTS_OK) {
    const int received = recv(accepted, (char *)input, (int)sizeof(input), 0);
    if (received <= 0) break;
  }
  chttp_h2_test_close_socket(accepted);
  if (server->status == SALTS_OK) chttp_h2_test_serve_one(server, 1u, 0);
}

static int chttp_h2_tls_server_flush(chttp_h2_tls_server *server) {
  const uint8_t *wire = NULL;
  void *owned = NULL;
  ptrdiff_t wire_size;
  int status;
  if (server->send_active || !chttp_h2_proto_want_write(server->protocol)) return SALTS_OK;
  wire_size = chttp_h2_proto_send(server->protocol, &wire);
  if (wire_size <= 0) return SALTS_EPROTO;
  owned = malloc((size_t)wire_size);
  if (owned == NULL) return SALTS_ENOMEM;
  memcpy(owned, wire, (size_t)wire_size);
  status =
      chttp_cnet_send_owned_malloc(&server->network, server->connection, &owned, (size_t)wire_size);
  if (owned != NULL) free(owned);
  if (status == SALTS_OK) server->send_active = 1;
  return status;
}

static int chttp_h2_tls_server_on_end(void *user, int32_t stream_id, int end_stream) {
  static const chttp_h2_hpack_header response_headers[] = {
      {":status", sizeof(":status") - 1u, "200", sizeof("200") - 1u},
      {"content-length", sizeof("content-length") - 1u, "3", sizeof("3") - 1u},
      {"x-transport", sizeof("x-transport") - 1u, "tls-h2", sizeof("tls-h2") - 1u}};
  static const uint8_t body[] = {'t', 'l', 's'};
  chttp_h2_tls_server *server = (chttp_h2_tls_server *)user;
  (void)end_stream;
  if (chttp_h2_proto_submit_response(server->protocol, stream_id, response_headers,
                                     sizeof(response_headers) / sizeof(response_headers[0]), body,
                                     sizeof(body)) != 0)
    return -1;
  server->response_submitted = 1;
  return 0;
}

static void chttp_h2_tls_server_state(void *user, cnet_connection connection,
                                      cnet_connection_state state, const cnet_error *error) {
  chttp_h2_tls_server *server = (chttp_h2_tls_server *)user;
  if (server->connection.slot != connection.slot ||
      server->connection.generation != connection.generation)
    return;
  if (state == CNET_CONNECTION_CONNECTED) {
    server->connected = 1;
    server->status = cnet_receive(&server->network, connection, 1u);
  } else if (state == CNET_CONNECTION_CLOSED || state == CNET_CONNECTION_FAILED) {
    if (state == CNET_CONNECTION_FAILED && server->status == SALTS_OK)
      server->status = error != NULL ? error->status : SALTS_EIO;
    server->terminal = 1;
  }
}

static void chttp_h2_tls_server_receive(void *user, cnet_connection connection,
                                        const cnet_receive_view *view) {
  chttp_h2_tls_server *server = (chttp_h2_tls_server *)user;
  ptrdiff_t consumed;
  if (server->connection.slot != connection.slot ||
      server->connection.generation != connection.generation || view == NULL ||
      view->kind != CNET_MESSAGE_BYTES) {
    server->status = SALTS_EPROTO;
    return;
  }
  consumed = chttp_h2_proto_recv(server->protocol, (const uint8_t *)view->data, view->size);
  if (consumed < 0 || (size_t)consumed != view->size) {
    server->status = SALTS_EPROTO;
    (void)cnet_close(&server->network, connection);
    return;
  }
  server->status = chttp_h2_tls_server_flush(server);
  if (server->status == SALTS_OK && !server->response_submitted)
    server->status = cnet_receive(&server->network, connection, 1u);
}

static void chttp_h2_tls_server_send(void *user, cnet_connection connection, size_t size) {
  chttp_h2_tls_server *server = (chttp_h2_tls_server *)user;
  (void)size;
  if (server->connection.slot != connection.slot ||
      server->connection.generation != connection.generation)
    return;
  server->send_active = 0;
  server->status = chttp_h2_tls_server_flush(server);
  /* flush may have admitted the response behind a previous SETTINGS send.
   * Empty encoder output does not mean that new native send has completed. */
  if (server->status == SALTS_OK && !server->send_active && server->response_submitted &&
      !chttp_h2_proto_want_write(server->protocol))
    server->status = cnet_close(&server->network, connection);
}

static void chttp_h2_tls_server_run(void *user) {
  chttp_h2_tls_server *server = (chttp_h2_tls_server *)user;
  chttp_h2_proto_callbacks protocol_callbacks = {0};
  cnet_observer observer;
  uint64_t deadline;
  int ready = 0;
  if (server == NULL) return;
  /* Retained sends are admitted on the thread that initializes the client. */
  server->status = cnet_client_init(&server->network, &server->network_config);
  if (server->status != SALTS_OK) goto cleanup;
  protocol_callbacks.user_data = server;
  protocol_callbacks.on_end_headers = chttp_h2_tls_server_on_end;
  server->protocol = chttp_h2_proto_create(CHTTP_H2_PROTO_SERVER, NULL, &protocol_callbacks);
  if (server->protocol == NULL) {
    server->status = SALTS_ENOMEM;
    goto cleanup;
  }
  server->status = cnet_listener_wait(&server->listener, CHTTP_H2_TEST_TIMEOUT_MS, &ready);
  observer = (cnet_observer){.on_state = chttp_h2_tls_server_state,
                             .on_receive = chttp_h2_tls_server_receive,
                             .user = server,
                             .on_send = chttp_h2_tls_server_send};
  if (server->status == SALTS_OK && !ready) server->status = SALTS_ETIMEDOUT;
  if (server->status == SALTS_OK)
    server->status = cnet_listener_accept_tls(&server->listener, &server->network, &server->tls,
                                              &observer, &server->connection);
  deadline = monotonic_ms() + CHTTP_H2_TEST_TIMEOUT_MS;
  while (server->status == SALTS_OK && !server->terminal && monotonic_ms() < deadline) {
    size_t events = 0u;
    const int status = cnet_client_poll(&server->network, 5u, &events);
    if (server->status == SALTS_OK) server->status = status;
  }
  if (server->status == SALTS_OK && !server->terminal) server->status = SALTS_ETIMEDOUT;
cleanup:
  (void)cnet_listener_close(&server->listener);
  (void)cnet_listener_destroy(&server->listener);
  if (server->network.impl != NULL) {
    (void)cnet_client_stop(&server->network, CHTTP_H2_TEST_TIMEOUT_MS);
    (void)cnet_client_destroy(&server->network);
  }
  (void)cnet_tls_server_destroy(&server->tls);
  chttp_h2_proto_destroy(server->protocol);
  server->protocol = NULL;
}

static void chttp_h2_test_on_complete(void *user, chttp_request request,
                                      const chttp_response_view *response,
                                      const chttp_error *error) {
  chttp_h2_test_completion *completion = (chttp_h2_test_completion *)user;
  const size_t index = completion->count;
  (void)request;
  if (index >= sizeof(completion->statuses) / sizeof(completion->statuses[0])) return;
  completion->statuses[index] = error == NULL ? SALTS_OK : error->status;
  completion->stages[index] = error == NULL ? NULL : error->stage;
  if (response != NULL) {
    const size_t body_size = response->body_size < sizeof(completion->bodies[index]) - 1u
                                 ? response->body_size
                                 : sizeof(completion->bodies[index]) - 1u;
    completion->response_statuses[index] = response->status_code;
    if (body_size != 0u) memcpy(completion->bodies[index], response->body, body_size);
    completion->bodies[index][body_size] = '\0';
  }
  ++completion->count;
}

static void chttp_h2_test_no_replay(bool goaway, bool recovery) {
  chttp_client client = {0};
  chttp_client_config config = chttp_h2_test_config();
  chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
  chttp_h2_test_server server = {0};
  sync_thread_t thread = NULL;
  chttp_response response = {0};
  chttp_error first_error = {0}, error = {0};
  chttp_options options;
  chttp_connection_recovery_options policy = CHTTP_CONNECTION_RECOVERY_OPTIONS_INIT;
  char uri[64], authority[64];
  uint16_t port = 0u;
  int first_status, next_status, close_status;
  check_equal(chttp_client_init(&client, &config), SALTS_OK);
  if (recovery) {
    policy.max_attempts = 3u;
    policy.episode_timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS;
    check_equal(chttp_client_set_connection_recovery(&client, &policy), SALTS_OK);
  }
  check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
  check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
  check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
  server.listener = listener;
  server.expected_requests = 2u;
  server.empty_responses = 1;
  server.refuse_first_stream = !goaway;
  server.unprocessed_goaway = goaway;
  check_equal(sync_thread_create(&thread,
      goaway ? chttp_h2_test_serve_goaway : chttp_h2_test_serve, &server), SALTS_OK);
  options = (chttp_options){.connection_uri = uri, .authority = authority,
      .target = "/original", .timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS,
      .protocol = CHTTP_HTTP_2};
  /* Even GET plus protocol-not-executed evidence is not replay permission.
   * Only this second explicit call may send another application request. */
  first_status = chttp_get(&client, &options, &response, &first_error);
  chttp_response_destroy(&response);
  options.target = "/explicit-next";
  next_status = chttp_get(&client, &options, &response, &error);
  chttp_response_destroy(&response);
  close_status = chttp_client_destroy(&client, CHTTP_H2_TEST_TIMEOUT_MS);
  check_equal(sync_thread_join(&thread), SALTS_OK);
  sync_thread_destroy(&thread);
  chttp_h2_test_close_socket(listener);
  check_equal(close_status, SALTS_OK);
  check_equal(first_status, SALTS_ECONNRESET);
  check_equal(first_error.native_status, (int)CHTTP_H2_ERR_REFUSED_STREAM);
  check_equal(first_error.stage, "h2-refused-stream");
  check_equal(next_status, SALTS_OK);
  check_equal(server.status, SALTS_OK);
  check_equal(server.request_count, (size_t)2u);
  check_equal(server.accepted_connections, goaway ? (size_t)2u : (size_t)1u);
  check_equal(server.paths[0], "/original");
  check_equal(server.paths[1], "/explicit-next");
}

typedef enum h2_retry_case {
  H2_RETRY_SUCCESS, H2_RETRY_GOAWAY, H2_RETRY_BYTE_BUDGET, H2_RETRY_DEADLINE,
  H2_RETRY_ONE_ATTEMPT, H2_RETRY_EXHAUSTED, H2_RETRY_PARTIAL_RESPONSE,
  H2_RETRY_PROTOCOL_ERROR, H2_RETRY_WIRE_PREFIX, H2_RETRY_TRANSPORT,
  H2_RETRY_UNKNOWN_POST, H2_RETRY_IDEMPOTENT_POST, H2_RETRY_CUMULATIVE_BUDGET,
  H2_RETRY_PROCESSED_GOAWAY_ERROR
} h2_retry_case;

static void chttp_h2_test_logical_retry(h2_retry_case mode, chttp_method method) {
  chttp_client client = {0};
  chttp_client_config config = chttp_h2_test_config();
  chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
  chttp_h2_test_server server = {0};
  sync_thread_t thread = NULL;
  chttp_response response = {0};
  chttp_error error = {0};
  chttp_options options;
  chttp_retry_options policy = CHTTP_RETRY_OPTIONS_INIT;
  char uri[64], authority[64];
  uint16_t port = 0u;
  int status, close_status, pending_retry = 0;
  const bool succeeds = mode == H2_RETRY_SUCCESS || mode == H2_RETRY_GOAWAY ||
      mode == H2_RETRY_TRANSPORT || mode == H2_RETRY_IDEMPOTENT_POST;
  const bool transport = mode == H2_RETRY_TRANSPORT || mode == H2_RETRY_UNKNOWN_POST ||
      mode == H2_RETRY_IDEMPOTENT_POST;
  policy.max_attempts = mode == H2_RETRY_ONE_ATTEMPT ? 1u : 3u;
  policy.retry_body_byte_budget = mode == H2_RETRY_BYTE_BUDGET ? 0u : 6u;
  if (mode == H2_RETRY_CUMULATIVE_BUDGET) policy.retry_body_byte_budget = 3u;
  policy.application_declares_idempotent = mode == H2_RETRY_IDEMPOTENT_POST;
  if (mode == H2_RETRY_DEADLINE) {
    policy.initial_backoff_ms = 20000u;
    policy.maximum_backoff_ms = 20000u;
  }
  check_equal(chttp_client_init(&client, &config), SALTS_OK);
  if (mode == H2_RETRY_PROCESSED_GOAWAY_ERROR) {
    chttp_connection_recovery_options recovery = CHTTP_CONNECTION_RECOVERY_OPTIONS_INIT;
    recovery.max_attempts = 3u;
    recovery.episode_timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS;
    check_equal(chttp_client_set_connection_recovery(&client, &recovery), SALTS_OK);
  }
  check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
  check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
  check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
  server.listener = listener;
  server.expected_requests = succeeds ? 2u : mode == H2_RETRY_EXHAUSTED ? 3u : 1u;
  if (mode == H2_RETRY_CUMULATIVE_BUDGET) server.expected_requests = 2u;
  server.empty_responses = 1;
  server.partial_then_refuse = mode == H2_RETRY_PARTIAL_RESPONSE;
  server.partial_wire_response = mode == H2_RETRY_WIRE_PREFIX;
  server.drop_first_response = transport;
  server.unprocessed_goaway = mode == H2_RETRY_GOAWAY || mode == H2_RETRY_PROTOCOL_ERROR ||
      mode == H2_RETRY_PROCESSED_GOAWAY_ERROR;
  server.goaway_last_current = mode == H2_RETRY_PROCESSED_GOAWAY_ERROR;
  server.goaway_error = mode == H2_RETRY_PROTOCOL_ERROR || server.goaway_last_current
      ? CHTTP_H2_ERR_PROTOCOL_ERROR : 0u;
  server.refuse_responses = server.partial_then_refuse || server.unprocessed_goaway ||
      transport || server.partial_wire_response
      ? 0u : mode == H2_RETRY_EXHAUSTED ? 3u :
      mode == H2_RETRY_CUMULATIVE_BUDGET ? 2u : 1u;
  check_equal(sync_thread_create(&thread, mode == H2_RETRY_GOAWAY ? chttp_h2_test_serve_goaway :
      transport && succeeds ? chttp_h2_test_serve_transport_loss : chttp_h2_test_serve,
      &server), SALTS_OK);
  options = (chttp_options){.connection_uri = uri, .authority = authority,
      .target = "/retry", .timeout_ms = mode == H2_RETRY_ONE_ATTEMPT ? 0u : CHTTP_H2_TEST_TIMEOUT_MS,
      .protocol = CHTTP_HTTP_2, .body = "abc", .body_size = 3u};
  status = chttp_request_retry(&client, method, &options, &policy, &response, &error);
  if (succeeds && status != SALTS_OK)
    info("retry result mode=%d status=%d native=%d stage=%s", (int)mode,
         status, error.native_status, error.stage != NULL ? error.stage : "");
  if (mode == H2_RETRY_WIRE_PREFIX || mode == H2_RETRY_PROCESSED_GOAWAY_ERROR) {
    fd_set pending;
    struct timeval wait = {0};
    FD_ZERO(&pending);
    FD_SET(listener, &pending);
    /* No speculative retry connection may remain queued at the real peer. */
#if defined(_WIN32)
    pending_retry = select(0, &pending, NULL, NULL, &wait);
#else
    pending_retry = select(listener + 1, &pending, NULL, NULL, &wait);
#endif
  }
  chttp_response_destroy(&response);
  close_status = chttp_client_destroy(&client, CHTTP_H2_TEST_TIMEOUT_MS);
  check_equal(sync_thread_join(&thread), SALTS_OK);
  sync_thread_destroy(&thread);
  chttp_h2_test_close_socket(listener);
  check_equal(close_status, SALTS_OK);
  check_equal(pending_retry, 0);
  check_equal(server.status, SALTS_OK);
  check_equal(server.request_count, server.expected_requests);
  check_equal(server.accepted_connections, mode == H2_RETRY_GOAWAY || (transport && succeeds)
      ? (size_t)2u : (size_t)1u);
  if (succeeds) {
    check_equal(status, SALTS_OK);
    check_equal(server.paths[0], "/retry");
    check_equal(server.paths[1], "/retry");
  } else if (mode == H2_RETRY_WIRE_PREFIX || mode == H2_RETRY_PROCESSED_GOAWAY_ERROR) {
    check_not_equal(status, SALTS_OK);
  } else {
    check_equal(status, mode == H2_RETRY_BYTE_BUDGET || mode == H2_RETRY_CUMULATIVE_BUDGET
        ? SALTS_ENOBUFS :
        mode == H2_RETRY_DEADLINE ? SALTS_ETIMEDOUT : SALTS_ECONNRESET);
    if (mode != H2_RETRY_WIRE_PREFIX && !transport)
      check_equal(error.native_status, (int)CHTTP_H2_ERR_REFUSED_STREAM);
  }
}

typedef struct h1_retry_peer {
  chttp_h2_test_server server;
  bool partial;
  bool http_failure;
  bool download;
  const char *mutate_path;
} h1_retry_peer;

static void chttp_h1_test_retry_peer(void *user) {
  h1_retry_peer *peer = user;
  chttp_h2_test_server *server = &peer->server;
  static const char ok[] = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  static const char failure[] = "HTTP/1.1 503 Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  static const char partial[] = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nx";
  for (size_t index = 0u; index < server->expected_requests && server->status == SALTS_OK; ++index) {
    chttp_h2_test_socket accepted = accept(server->listener, NULL, NULL);
    char input[4096] = {0};
    size_t used = 0u;
    if (accepted == CHTTP_H2_TEST_INVALID_SOCKET) { server->status = SALTS_EIO; break; }
    ++server->accepted_connections;
    server->status = chttp_h2_test_set_timeout(accepted);
    while (server->status == SALTS_OK) {
      char *end = strstr(input, "\r\n\r\n");
      if (end != NULL && used >= (size_t)(end + 4u - input) + (peer->download ? 0u : 3u)) {
        if (!peer->download && memcmp(end + 4u, "abc", 3u) != 0) server->status = SALTS_EPROTO;
        else ++server->request_count;
        break;
      }
      if (used == sizeof(input) - 1u) { server->status = SALTS_EMSGSIZE; break; }
      const int received = recv(accepted, input + used, (int)(sizeof(input) - used - 1u), 0);
      if (received <= 0) { server->status = SALTS_EIO; break; }
      used += (size_t)received;
      input[used] = '\0';
    }
    if (server->status == SALTS_OK && (index != 0u || peer->partial || peer->http_failure)) {
      const char *wire = index != 0u ? (peer->download ?
          "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nyz" : ok) :
          peer->partial ? partial : failure;
      server->status = chttp_h2_test_send_all(accepted, wire, strlen(wire));
    }
    if (index == 0u && peer->mutate_path != NULL &&
        tt_write_file(peer->mutate_path, "changed", 7u) != 0) server->status = SALTS_EIO;
    chttp_h2_test_close_socket(accepted);
  }
}

static void chttp_h1_test_logical_retry(chttp_method method, bool idempotent,
    bool partial, bool http_failure) {
  chttp_client client = {0};
  chttp_client_config config = chttp_h2_test_config();
  h1_retry_peer peer = {.partial = partial, .http_failure = http_failure};
  sync_thread_t thread = NULL;
  chttp_response response = {0};
  chttp_error error = {0};
  chttp_retry_options retry = CHTTP_RETRY_OPTIONS_INIT;
  chttp_options options;
  uint16_t port = 0u;
  char uri[64];
  int status, next_status, close_status;
  unsigned int response_status;
  const bool allowed = !partial && !http_failure && (method == CHTTP_METHOD_GET || idempotent);
  check_equal(chttp_client_init(&client, &config), SALTS_OK);
  check_equal(chttp_h2_test_listener(&peer.server.listener, &port), SALTS_OK);
  check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
  peer.server.expected_requests = allowed ? 3u : 2u;
  check_equal(sync_thread_create(&thread, chttp_h1_test_retry_peer, &peer), SALTS_OK);
  retry.max_attempts = 3u;
  retry.retry_body_byte_budget = 3u;
  retry.application_declares_idempotent = idempotent;
  retry.initial_backoff_ms = 10u;
  retry.maximum_backoff_ms = 20u;
  retry.jitter_seed = 7u;
  options = (chttp_options){.connection_uri = uri, .authority = "retry.test", .target = "/retry",
      .body = "abc", .body_size = 3u, .timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS};
  status = chttp_request_retry(&client, method, &options, &retry, &response, &error);
  response_status = response.status_code;
  chttp_response_destroy(&response);
  next_status = chttp_get(&client, &options, &response, &error);
  chttp_response_destroy(&response);
  close_status = chttp_client_destroy(&client, CHTTP_H2_TEST_TIMEOUT_MS);
  check_equal(sync_thread_join(&thread), SALTS_OK);
  sync_thread_destroy(&thread);
  chttp_h2_test_close_socket(peer.server.listener);
  check_equal(close_status, SALTS_OK);
  check_equal(next_status, SALTS_OK);
  check_equal(peer.server.status, SALTS_OK);
  check_equal(peer.server.request_count, peer.server.expected_requests);
  check_equal(peer.server.accepted_connections, peer.server.expected_requests);
  if (allowed || http_failure) check_equal(status, SALTS_OK);
  else check_not_equal(status, SALTS_OK);
  if (http_failure) check_equal(response_status, 503u);
}

typedef struct async_retry_probe {
  chttp_async_client *client;
  size_t offset, sink_bytes, writes, rewinds, rollbacks, completions;
  int status, hook_status, reentry;
  unsigned int response_status;
} async_retry_probe;
static int async_retry_read(void *user, void *buffer, size_t capacity, size_t *size) {
  async_retry_probe *p = user;
  *size = 3u-p->offset;
  if (*size > capacity) *size = capacity;
  memcpy(buffer, "abc"+p->offset, *size); p->offset += *size;
  return SALTS_OK;
}
static int async_retry_write(void *user, const void *data, size_t size) {
  async_retry_probe *p = user;
  (void)data; p->sink_bytes += size; ++p->writes;
  return SALTS_OK;
}
static int async_retry_rewind(void *user) {
  async_retry_probe *p = user; ++p->rewinds; p->offset = 0u; return p->hook_status;
}
static int async_retry_rollback(void *user) {
  async_retry_probe *p = user; ++p->rollbacks; p->sink_bytes = 0u; return p->hook_status;
}
static void async_retry_complete(void *user, chttp_logical_request request,
    const chttp_response_view *response, const chttp_error *error) {
  async_retry_probe *p = user;
  (void)request;
  ++p->completions; p->status = error == NULL ? SALTS_OK : error->status;
  if (response != NULL) p->response_status = response->status_code;
  size_t completions;
  p->reentry = chttp_async_client_poll(p->client, 0u, &completions);
}
enum async_retry_mode { ASYNC_RETRY_MEMORY, ASYNC_RETRY_STREAM, ASYNC_RETRY_ROLLBACK,
  ASYNC_RETRY_HOOK_FAILURE, ASYNC_RETRY_DEADLINE, ASYNC_RETRY_BUDGET, ASYNC_RETRY_CANCEL,
  ASYNC_RETRY_STOP, ASYNC_RETRY_PARTIAL_MEMORY };
static void chttp_test_async_retry(bool h2, enum async_retry_mode mode) {
  chttp_async_client client = {0};
  chttp_client_config config = chttp_h2_test_config();
  h1_retry_peer h1 = {.partial = mode == ASYNC_RETRY_ROLLBACK || mode == ASYNC_RETRY_PARTIAL_MEMORY};
  chttp_h2_test_server h2peer = {.refuse_first_stream = 1, .empty_responses = 1};
  chttp_h2_test_server *server = h2 ? &h2peer : &h1.server;
  const bool success = mode <= ASYNC_RETRY_ROLLBACK;
  server->expected_requests = success ? 2u : 1u;
  check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
  uint16_t port;
  check_equal(chttp_h2_test_listener(&server->listener, &port), SALTS_OK);
  char uri[64];
  check_true(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", port) > 0);
  sync_thread_t thread = NULL;
  check_equal(sync_thread_create(&thread, h2 ? chttp_h2_test_serve : chttp_h1_test_retry_peer,
      h2 ? (void *)server : (void *)&h1), SALTS_OK);
  async_retry_probe probe = {.client = &client,
      .hook_status = mode == ASYNC_RETRY_HOOK_FAILURE ? SALTS_EIO : SALTS_OK};
  chttp_body_source source = {.read = async_retry_read, .user = &probe,
      .content_length = 3u, .content_length_known = 1};
  chttp_body_sink sink = {.write = async_retry_write, .user = &probe};
  chttp_request_replay replay = {&probe, async_retry_rewind, async_retry_rollback};
  chttp_request_options request = {.connection_uri = uri, .authority = "retry.test",
      .target = "/async-retry", .method = CHTTP_METHOD_PUT,
      .protocol = h2 ? CHTTP_HTTP_2 : CHTTP_HTTP_1_1};
  if (mode == ASYNC_RETRY_MEMORY || mode >= ASYNC_RETRY_DEADLINE) {
    request.body = "abc"; request.body_size = 3u;
  } else { request.body_source = &source; request.body_sink = &sink; }
  chttp_retry_options retry = CHTTP_RETRY_OPTIONS_INIT;
  retry.max_attempts = 2u; retry.retry_body_byte_budget = mode == ASYNC_RETRY_BUDGET ? 0u : 3u;
  if (mode >= ASYNC_RETRY_DEADLINE && mode != ASYNC_RETRY_BUDGET)
    retry.initial_backoff_ms = retry.maximum_backoff_ms = 20000u;
  if (mode == ASYNC_RETRY_CANCEL || mode == ASYNC_RETRY_STOP) {
    retry.initial_backoff_ms = retry.maximum_backoff_ms = 1000u;
    retry.jitter_seed = 1u;
  }
  const chttp_request_timeouts timeouts = {mode == ASYNC_RETRY_DEADLINE ? 60u : 5000u, 0u};
  chttp_logical_request logical;
  if (request.body_source != NULL) {
    check_equal(chttp_async_client_submit_retry(&client, &request, &timeouts, &retry, NULL,
        async_retry_complete, &probe, &logical), SALTS_ENOTSUP);
    check_equal(logical.generation, 0u);
  }
  check_equal(chttp_async_client_submit_retry(&client, &request, &timeouts, &retry, &replay,
      async_retry_complete, &probe, &logical), SALTS_OK);
  memset(uri, 'x', strlen(uri));
  size_t delivered = 0u;
  const uint64_t deadline = monotonic_ms()+5000u;
  const uint64_t cancel_at = monotonic_ms()+50u;
  bool canceled = false;
  while (probe.completions == 0u && monotonic_ms() < deadline) {
    size_t completions;
    check_equal(chttp_async_client_poll(&client, 10u, &completions), SALTS_OK);
    delivered += completions;
    if (!canceled && (mode == ASYNC_RETRY_CANCEL || mode == ASYNC_RETRY_STOP) &&
        monotonic_ms() >= cancel_at) {
      canceled = true;
      if (mode == ASYNC_RETRY_CANCEL)
        check_equal(chttp_async_logical_request_cancel(&client, logical), SALTS_OK);
      else check_equal(chttp_async_client_stop(&client, 5000u), SALTS_OK);
    }
  }
  check_equal(probe.completions, 1u); check_equal(probe.reentry, SALTS_EBUSY);
  if (mode != ASYNC_RETRY_STOP) check_equal(delivered, 1u);
  check_equal(probe.status, success ? SALTS_OK : mode == ASYNC_RETRY_HOOK_FAILURE ? SALTS_EIO :
      mode == ASYNC_RETRY_DEADLINE ? SALTS_ETIMEDOUT : mode == ASYNC_RETRY_BUDGET ? SALTS_ENOBUFS :
      mode == ASYNC_RETRY_CANCEL ? SALTS_ECANCELED : mode == ASYNC_RETRY_PARTIAL_MEMORY ? SALTS_EPROTO : SALTS_ESHUTDOWN);
  check_equal(chttp_async_client_stop(&client, 5000u), SALTS_OK);
  check_equal(chttp_async_client_destroy(&client), SALTS_OK);
  check_equal(sync_thread_join(&thread), SALTS_OK); sync_thread_destroy(&thread);
  chttp_h2_test_close_socket(server->listener);
  check_equal(server->status, SALTS_OK); check_equal(server->request_count, success ? 2u : 1u);
  if (mode == ASYNC_RETRY_STREAM || mode == ASYNC_RETRY_ROLLBACK) {
    check_equal(probe.rewinds, 1u); check_equal(probe.rollbacks, 1u);
    check_equal(probe.sink_bytes, 0u);
  }
  if (mode == ASYNC_RETRY_ROLLBACK) check_greater(probe.writes, 0u);
}

static void chttp_test_async_file_retry(bool h2, bool download, bool changed, bool budget_failure) {
  chttp_async_client client = {0};
  chttp_client_config config = chttp_h2_test_config();
  check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
  char *path = tt_make_temp_file("chttp-retry-file", ".dat");
  check_not_null(path);
  check_equal(tt_write_file(path, download ? "old" : "abc", 3u), 0);
  h1_retry_peer h1 = {.partial = download, .download = download,
      .mutate_path = changed ? path : NULL};
  chttp_h2_test_server h2peer = {.refuse_first_stream = 1, .parse_until_close = 1,
      .expected_upload = download ? NULL : "abc"};
  chttp_h2_test_server *server = h2 ? &h2peer : &h1.server;
  server->expected_requests = changed || budget_failure ? 1u : 2u;
  uint16_t port;
  check_equal(chttp_h2_test_listener(&server->listener, &port), SALTS_OK);
  char uri[64];
  check_true(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", port) > 0);
  sync_thread_t thread = NULL;
  check_equal(sync_thread_create(&thread, h2 ? chttp_h2_test_serve_until_client_goaway : chttp_h1_test_retry_peer,
      h2 ? (void *)server : (void *)&h1), SALTS_OK);
  async_retry_probe probe = {.client = &client};
  chttp_request_options request = {.connection_uri = uri, .authority = "retry.file", .target = "/file",
      .method = download ? CHTTP_METHOD_GET : CHTTP_METHOD_PUT,
      .protocol = h2 ? CHTTP_HTTP_2 : CHTTP_HTTP_1_1};
  chttp_retry_options retry = CHTTP_RETRY_OPTIONS_INIT;
  retry.max_attempts = budget_failure ? 1u : 2u; retry.retry_body_byte_budget = 3u;
  const chttp_request_timeouts timeouts = {5000u, 0u};
  const chttp_retry_files files = {.upload_path = download ? NULL : path,
      .download_path = download ? path : NULL};
  chttp_logical_request logical;
  check_equal(chttp_async_client_submit_file_retry(&client, &request, &timeouts, &retry, &files,
      async_retry_complete, &probe, &logical), SALTS_OK);
  check_equal(probe.completions, 0u);
  const uint64_t deadline = monotonic_ms()+5000u;
  while (probe.completions == 0u && monotonic_ms() < deadline) {
    size_t completions;
    check_equal(chttp_async_client_poll(&client, 10u, &completions), SALTS_OK);
  }
  check_equal(probe.completions, 1u);
  check_equal(probe.status, changed ? SALTS_EIO : budget_failure ? SALTS_EPROTO : SALTS_OK);
  check_equal(chttp_async_client_stop(&client, 5000u), SALTS_OK);
  check_equal(chttp_async_client_destroy(&client), SALTS_OK);
  check_equal(sync_thread_join(&thread), SALTS_OK); sync_thread_destroy(&thread);
  chttp_h2_test_close_socket(server->listener);
  check_equal(server->status, SALTS_OK); check_equal(server->request_count, server->expected_requests);
  if (download) {
    FILE *file = fopen(path, "rb"); check_not_null(file);
    char contents[8] = {0}; const size_t size = fread(contents, 1u, sizeof(contents), file);
    check_equal(fclose(file), 0);
    bool preserved = budget_failure;
    check_equal(size, preserved ? 3u : 2u);
    check_equal(memcmp(contents, preserved ? "old" : h2 ? "ok" : "yz", size), 0);
  }
  check_equal(tt_remove_file(path), 0); free(path);
}

enum { CHTTP_H1_TEST_PACE_MS = 200, CHTTP_H1_TEST_IDLE_MS = 600 };
static const char chttp_h1_test_paced_body[] = "okay";

static void chttp_h1_test_paced_peer(void *user) {
  chttp_h2_test_server *server = user;
  chttp_h2_test_socket socket_value = accept(server->listener, NULL, NULL);
  if (socket_value == CHTTP_H2_TEST_INVALID_SOCKET) { server->status = SALTS_EIO; return; }
  ++server->accepted_connections;
  server->status = chttp_h2_test_set_timeout(socket_value);
  char input[1024] = {0}; size_t used = 0u;
  while (server->status == SALTS_OK && strstr(input, "\r\n\r\n") == NULL) {
    const int received = recv(socket_value, input+used, (int)(sizeof(input)-used-1u), 0);
    if (received <= 0) { server->status = SALTS_EIO; break; }
    used += (size_t)received; input[used] = '\0';
    if (used == sizeof(input)-1u) { server->status = SALTS_EMSGSIZE; break; }
  }
  static const char headers[] = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\n";
  if (server->status == SALTS_OK) server->status = chttp_h2_test_send_all(socket_value, headers, sizeof(headers)-1u);
  for (size_t i = 0u; i < sizeof(chttp_h1_test_paced_body)-1u && server->status == SALTS_OK; ++i) {
    sleep_ms(CHTTP_H1_TEST_PACE_MS);
    server->status = chttp_h2_test_send_all(socket_value, chttp_h1_test_paced_body+i, 1u);
  }
  chttp_h2_test_close_socket(socket_value);
}

static void chttp_test_h1_timer(const chttp_request_timeouts timeouts, const char *timeout_stage) {
  chttp_async_client client = {0};
  chttp_client_config config = chttp_h2_test_config();
  check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
  chttp_h2_test_server peer = {0};
  uint16_t port;
  check_equal(chttp_h2_test_listener(&peer.listener, &port), SALTS_OK);
  char uri[64]; check_true(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", port) > 0);
  sync_thread_t thread = NULL;
  check_equal(sync_thread_create(&thread, chttp_h1_test_paced_peer, &peer), SALTS_OK);
  chttp_h2_test_completion completion = {0};
  const chttp_request_options options = {.connection_uri = uri, .authority = "timer.test", .target = "/",
      .method = CHTTP_METHOD_GET, .protocol = CHTTP_HTTP_1_1,
      .on_complete = chttp_h2_test_on_complete, .user = &completion};
  chttp_request request;
  check_equal(chttp_async_client_submit_with_timeouts(&client, &options, &timeouts, &request), SALTS_OK);
  const uint64_t deadline = monotonic_ms()+5000u;
  while (completion.count == 0u && monotonic_ms() < deadline) {
    size_t count; check_equal(chttp_async_client_poll(&client, 1000u, &count), SALTS_OK);
  }
  check_equal(chttp_async_client_stop(&client, 5000u), SALTS_OK);
  check_equal(chttp_async_client_destroy(&client), SALTS_OK);
  check_equal(sync_thread_join(&thread), SALTS_OK); sync_thread_destroy(&thread);
  chttp_h2_test_close_socket(peer.listener);
  check_equal(completion.count, 1u);
  check_equal(completion.statuses[0], timeout_stage ? SALTS_ETIMEDOUT : SALTS_OK);
  check_equal(peer.accepted_connections, 1u);
  if (timeout_stage) {
    check_equal(completion.stages[0], timeout_stage);
  } else {
    check_equal(completion.bodies[0], chttp_h1_test_paced_body);
    check_equal(peer.status, SALTS_OK);
  }
}

spec("CHTTP HTTP/2 client") {
  group("HTTP1 request timers") {
    it("keeps the total deadline fixed during response progress") {
      chttp_test_h1_timer((chttp_request_timeouts){500u, CHTTP_H1_TEST_IDLE_MS}, "http-deadline");
    }
    it("expires a stalled response independently") {
      chttp_test_h1_timer((chttp_request_timeouts){2500u, 100u}, "response-idle-timeout");
    }
    it("renews only the response idle budget") {
      /* Four paced bytes take at least 800 ms, with each gap below the 600 ms idle limit. */
      chttp_test_h1_timer((chttp_request_timeouts){2500u, CHTTP_H1_TEST_IDLE_MS}, NULL);
    }
  }
  group("asynchronous file replay") {
    it("reopens an H1 upload source") { chttp_test_async_file_retry(false, false, false, false); }
    it("reopens an H2 upload source") { chttp_test_async_file_retry(true, false, false, false); }
    it("rejects a modified upload before replay") { chttp_test_async_file_retry(false, false, true, false); }
    it("truncates partial downloads and commits only the complete result") { chttp_test_async_file_retry(false, true, false, false); }
    it("commits an H2 download after a refused stream") { chttp_test_async_file_retry(true, true, false, false); }
    it("preserves the destination after a failed partial download") { chttp_test_async_file_retry(false, true, false, true); }
  }
  group("asynchronous logical retry") {
    it("replays an H1 memory request once") { chttp_test_async_retry(false, ASYNC_RETRY_MEMORY); }
    it("replays an H2 refused stream once") { chttp_test_async_retry(true, ASYNC_RETRY_MEMORY); }
    it("rewinds H1 sources after real transport settlement") { chttp_test_async_retry(false, ASYNC_RETRY_STREAM); }
    it("rewinds H2 sources after real stream settlement") { chttp_test_async_retry(true, ASYNC_RETRY_STREAM); }
    it("rolls back partial H1 response output") { chttp_test_async_retry(false, ASYNC_RETRY_ROLLBACK); }
    it("does not authorize partial memory replay with an unused rollback hook") { chttp_test_async_retry(false, ASYNC_RETRY_PARTIAL_MEMORY); }
    it("fails when source replay fails") { chttp_test_async_retry(false, ASYNC_RETRY_HOOK_FAILURE); }
    it("keeps one total deadline through backoff") { chttp_test_async_retry(true, ASYNC_RETRY_DEADLINE); }
    it("enforces the retry byte budget") { chttp_test_async_retry(true, ASYNC_RETRY_BUDGET); }
    it("cancels during backoff without another attempt") { chttp_test_async_retry(true, ASYNC_RETRY_CANCEL); }
    it("seals backoff work on stop") { chttp_test_async_retry(true, ASYNC_RETRY_STOP); }
  }
  it("explicitly replays an H1 GET body after a response-free transport loss") {
    chttp_h1_test_logical_retry(CHTTP_METHOD_GET, false, false, false);
  }
  it("refuses H1 POST replay after an unknown execution outcome") {
    chttp_h1_test_logical_retry(CHTTP_METHOD_POST, false, false, false);
  }
  it("permits H1 POST replay under the explicit application idempotency contract") {
    chttp_h1_test_logical_retry(CHTTP_METHOD_POST, true, false, false);
  }
  it("never replays an H1 GET after partial response output") {
    chttp_h1_test_logical_retry(CHTTP_METHOD_GET, false, true, false);
  }
  it("does not turn an HTTP 503 result into a retry trigger") {
    chttp_h1_test_logical_retry(CHTTP_METHOD_GET, false, false, true);
  }
  it("explicitly retries an H2 refused GET after the old stream settles") {
    chttp_h2_test_logical_retry(H2_RETRY_SUCCESS, CHTTP_METHOD_GET);
  }
  it("retries POST only when H2 proves that the attempt was not processed") {
    chttp_h2_test_logical_retry(H2_RETRY_SUCCESS, CHTTP_METHOD_POST);
  }
  it("retries a stream above GOAWAY Last-Stream-ID on a new H2 connection") {
    chttp_h2_test_logical_retry(H2_RETRY_GOAWAY, CHTTP_METHOD_POST);
  }
  it("enforces the cumulative retry body byte budget") {
    chttp_h2_test_logical_retry(H2_RETRY_BYTE_BUDGET, CHTTP_METHOD_POST);
  }
  it("debits the body budget across attempts rather than resetting it") {
    chttp_h2_test_logical_retry(H2_RETRY_CUMULATIVE_BUDGET, CHTTP_METHOD_POST);
  }
  it("does not start a backoff that cannot fit the total deadline") {
    chttp_h2_test_logical_retry(H2_RETRY_DEADLINE, CHTTP_METHOD_GET);
  }
  it("keeps the explicit retry initializer at one attempt") {
    chttp_h2_test_logical_retry(H2_RETRY_ONE_ATTEMPT, CHTTP_METHOD_GET);
  }
  it("returns the final original error after bounded retry attempts") {
    chttp_h2_test_logical_retry(H2_RETRY_EXHAUSTED, CHTTP_METHOD_GET);
  }
  it("does not retry REFUSED_STREAM after response headers have started") {
    chttp_h2_test_logical_retry(H2_RETRY_PARTIAL_RESPONSE, CHTTP_METHOD_GET);
  }
  it("does not authorize replay from an error GOAWAY") {
    chttp_h2_test_logical_retry(H2_RETRY_PROTOCOL_ERROR, CHTTP_METHOD_POST);
  }
  it("keeps error GOAWAY permanent when a previously accepted stream loses transport") {
    chttp_h2_test_logical_retry(H2_RETRY_PROCESSED_GOAWAY_ERROR, CHTTP_METHOD_GET);
  }
  it("does not replay when a partial H2 frame prevents response attribution") {
    chttp_h2_test_logical_retry(H2_RETRY_WIRE_PREFIX, CHTTP_METHOD_GET);
  }
  it("retries an explicitly enabled H2 GET after a response-free transport loss") {
    chttp_h2_test_logical_retry(H2_RETRY_TRANSPORT, CHTTP_METHOD_GET);
  }
  it("does not treat H2 transport loss as proof that POST was not executed") {
    chttp_h2_test_logical_retry(H2_RETRY_UNKNOWN_POST, CHTTP_METHOD_POST);
  }
  it("honors explicit application idempotence for H2 POST transport loss") {
    chttp_h2_test_logical_retry(H2_RETRY_IDEMPOTENT_POST, CHTTP_METHOD_POST);
  }
  it("does not replay GET after REFUSED_STREAM with the default policy") {
    chttp_h2_test_no_replay(false, false);
  }
  it("does not turn physical recovery into GET replay after REFUSED_STREAM") {
    chttp_h2_test_no_replay(false, true);
  }
  it("does not replay GET above GOAWAY Last-Stream-ID with the default policy") {
    chttp_h2_test_no_replay(true, false);
  }
  it("restores a GOAWAY connection only for the next explicit GET") {
    chttp_h2_test_no_replay(true, true);
  }
  it("validates explicit H2 receive-window policy before session creation") {
    chttp_async_client async = {0};
    chttp_client blocking = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_receive_window_policy policy =
        (chttp_h2_receive_window_policy)CHTTP_H2_RECEIVE_WINDOW_POLICY_INIT;

    check_equal(chttp_async_client_init(&async, &config), SALTS_OK);
    policy.size = 0u;
    check_equal(chttp_async_client_set_h2_receive_window_policy(
                    &async, &policy),
                SALTS_EINVAL);
    policy =
        (chttp_h2_receive_window_policy)CHTTP_H2_RECEIVE_WINDOW_POLICY_INIT;
    policy.connection_window = UINT32_C(65534);
    check_equal(chttp_async_client_set_h2_receive_window_policy(
                    &async, &policy),
                SALTS_EINVAL);
    policy.connection_window = UINT32_C(131072);
    policy.stream_window = UINT32_C(131072);
    check_equal(chttp_async_client_set_h2_receive_window_policy(
                    &async, &policy),
                SALTS_OK);
    check_equal(chttp_async_client_stop(&async, CHTTP_H2_TEST_TIMEOUT_MS),
                SALTS_OK);
    check_equal(chttp_async_client_destroy(&async), SALTS_OK);

    check_equal(chttp_client_init(&blocking, &config), SALTS_OK);
    check_equal(chttp_client_set_h2_receive_window_policy(
                    &blocking, &policy),
                SALTS_OK);
    check_equal(chttp_client_destroy(&blocking, CHTTP_H2_TEST_TIMEOUT_MS),
                SALTS_OK);
  }

  it("performs a blocking h2c prior-knowledge request without caller polling") {
    chttp_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_server server = {0};
    sync_thread_t thread = NULL;
    chttp_response response = {0};
    chttp_error error = {0};
    chttp_options options;
    char uri[64];
    char authority[64];
    uint16_t port = 0u;

    check_equal(chttp_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    server.expected_requests = 1u;
    check_equal(sync_thread_create(&thread, chttp_h2_test_serve, &server), SALTS_OK);
    options = (chttp_options){.connection_uri = uri,
                              .authority = authority,
                              .target = "/h2",
                              .timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS,
                              .protocol = CHTTP_HTTP_2};

    check_equal(chttp_get(&client, &options, &response, &error), SALTS_OK);
    check_equal(response.http_major, 2u);
    check_equal(response.http_minor, 0u);
    check_equal(response.status_code, 200u);
    check_equal(chttp_response_header(&response, "x-protocol"), "h2");
    check_equal(response.body, "ok", 2u);
    check_equal(response.body_size, 2u);
    chttp_response_destroy(&response);
    check_equal(chttp_client_destroy(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.status, SALTS_OK);
    check_equal(server.request_count, 1u);
    check_equal(server.path, "/h2");
    check_equal(server.accepted_connections, 1u);
    chttp_h2_test_close_socket(listener);
  }

  it("flushes GOAWAY before a blocking client closes its HTTP/2 session") {
    chttp_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_server server = {0};
    sync_thread_t thread = NULL;
    chttp_response response = {0};
    chttp_error error = {0};
    chttp_options options;
    char uri[64];
    char authority[64];
    uint16_t port = 0u;

    check_equal(chttp_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    server.expected_requests = 1u;
    server.parse_until_close = 1;
    check_equal(sync_thread_create(&thread, chttp_h2_test_serve_until_client_goaway, &server),
                SALTS_OK);
    options = (chttp_options){.connection_uri = uri,
                              .authority = authority,
                              .target = "/stop",
                              .timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS,
                              .protocol = CHTTP_HTTP_2};

    check_equal(chttp_get(&client, &options, &response, &error), SALTS_OK);
    chttp_response_destroy(&response);
    check_equal(chttp_client_destroy(&client, 0u), SALTS_ETIMEDOUT);
    check_equal(chttp_client_destroy(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.status, SALTS_OK);
    check_equal(server.received_goaway, 1);
    chttp_h2_test_close_socket(listener);
  }

  it("multiplexes concurrent targets from one authority on one connection") {
    chttp_async_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_server server = {0};
    chttp_h2_test_completion completion = {0};
    sync_thread_t thread = NULL;
    chttp_request first = {0};
    chttp_request second = {0};
    chttp_request_options options;
    char uri[64];
    char authority[64];
    uint16_t port = 0u;
    size_t completions = 0u;
    size_t poll_count = 0u;
    config.network.connection_capacity = 1u;

    check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    server.expected_requests = 2u;
    check_equal(sync_thread_create(&thread, chttp_h2_test_serve, &server), SALTS_OK);
    options = (chttp_request_options){.connection_uri = uri,
                                      .authority = authority,
                                      .target = "/first",
                                      .method = CHTTP_METHOD_GET,
                                      .on_complete = chttp_h2_test_on_complete,
                                      .user = &completion,
                                      .protocol = CHTTP_HTTP_2};

    check_equal(chttp_async_client_submit(&client, &options, &first), SALTS_OK);
    options.target = "/second";
    check_equal(chttp_async_client_submit(&client, &options, &second), SALTS_OK);
    check_equal(completion.count, 0u);
    while (completion.count < 2u && poll_count++ < 20u) {
      check_equal(chttp_async_client_poll(&client, 250u, &completions), SALTS_OK);
    }

    check_equal(completion.count, 2u);
    check_equal(completion.statuses[0], SALTS_OK);
    check_equal(completion.statuses[1], SALTS_OK);
    check_equal(completion.response_statuses[0], 200u);
    check_equal(completion.response_statuses[1], 200u);
    check_equal(completion.bodies[0], "ok");
    check_equal(completion.bodies[1], "ok");
    check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(chttp_async_client_destroy(&client), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.status, SALTS_OK);
    check_equal(server.request_count, 2u);
    check_equal(server.paths[0], "/first");
    check_equal(server.paths[1], "/second");
    check_equal(server.accepted_connections, 1u);
    chttp_h2_test_close_socket(listener);
  }

  group("per-stream request deadlines") {
    static chttp_async_client client;
    static chttp_h2_test_completion results[4];
    static chttp_h2_test_socket listener;
    static chttp_h2_test_server server;
    static sync_thread_t thread;
    static char uri[64];
    before_each() {
      chttp_client_config config = chttp_h2_test_config();
      uint16_t port;
      client = (chttp_async_client){0};
      memset(results, 0, sizeof(results));
      server = (chttp_h2_test_server){.parse_until_close = 1, .stall_path = "/stall", .paced_path = "/paced"};
      listener = CHTTP_H2_TEST_INVALID_SOCKET;
      thread = NULL;
      config.network.connection_capacity = 1u;
      config.request_capacity = 3u;
      check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
      check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
      check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned)port), 0);
      server.listener = listener;
      check_equal(sync_thread_create(&thread, chttp_h2_test_serve_until_client_goaway, &server), SALTS_OK);
    }
    after_each() {
      if (client.impl != NULL) {
        check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
        check_equal(chttp_async_client_destroy(&client), SALTS_OK);
      }
      if (thread != NULL) {
        check_equal(sync_thread_join(&thread), SALTS_OK);
        sync_thread_destroy(&thread);
      }
      chttp_h2_test_close_socket(listener);
    }
    for (unsigned kind = 0; kind < 3u; ++kind) {
      it("expires only the stalled stream with timer kind %u", kind) {
        chttp_request warm = {0}, stalled = {0}, sibling = {0}, reused = {0};
        chttp_request_options options = {.connection_uri = uri, .authority = "timer.test",
            .target = "/warm", .method = CHTTP_METHOD_GET, .protocol = CHTTP_HTTP_2,
            .on_complete = chttp_h2_test_on_complete, .user = &results[0]};
        size_t completions;
        uint64_t deadline = monotonic_ms() + CHTTP_H2_TEST_TIMEOUT_MS;
        check_equal(chttp_async_client_submit(&client, &options, &warm), SALTS_OK);
        while (results[0].count == 0u && monotonic_ms() < deadline)
          check_equal(chttp_async_client_poll(&client, 5u, &completions), SALTS_OK);
        check_equal(results[0].count, 1u);
        check_equal(results[0].statuses[0], SALTS_OK);
        const chttp_request_timeouts timeouts = {kind == 1u ? 0u : 200u, kind == 0u ? 0u : 40u};
        options.target = "/stall"; options.user = &results[1];
        check_equal(chttp_async_client_submit_with_timeouts(&client, &options, &timeouts, &stalled), SALTS_OK);
        options.target = "/sibling"; options.user = &results[2];
        check_equal(chttp_async_client_submit(&client, &options, &sibling), SALTS_OK);
        deadline = monotonic_ms() + CHTTP_H2_TEST_TIMEOUT_MS;
        while ((results[1].count == 0u || results[2].count == 0u) && monotonic_ms() < deadline)
          check_equal(chttp_async_client_poll(&client, 50u, &completions), SALTS_OK);
        check_equal(results[1].count, 1u);
        check_equal(results[1].statuses[0], SALTS_ETIMEDOUT);
        check_equal(results[1].stages[0], kind == 0u ? "http-deadline" : "response-idle-timeout");
        check_equal(results[2].count, 1u);
        check_equal(results[2].statuses[0], SALTS_OK);
        options.target = "/reused"; options.user = &results[3];
        check_equal(chttp_async_client_submit(&client, &options, &reused), SALTS_OK);
        deadline = monotonic_ms() + CHTTP_H2_TEST_TIMEOUT_MS;
        while (results[3].count == 0u && monotonic_ms() < deadline)
          check_equal(chttp_async_client_poll(&client, 5u, &completions), SALTS_OK);
        check_equal(results[3].count, 1u);
        check_equal(results[3].statuses[0], SALTS_OK);
        check_equal(chttp_async_request_cancel(&client, stalled), SALTS_ENOENT);
        check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
        check_equal(sync_thread_join(&thread), SALTS_OK);
        sync_thread_destroy(&thread); thread = NULL;
        check_equal(server.status, SALTS_OK);
        check_equal(server.accepted_connections, 1u);
        for (unsigned i = 0; i < 4u; ++i) check_equal(results[i].count, 1u);
      }
    }
    for (unsigned total = 0; total < 2u; ++total) {
      it("renews own-stream idle progress without extending total budget, total=%u", total) {
        chttp_request request = {0};
        /* Three paced gaps cross both the initial idle budget and the short total deadline. */
        const chttp_request_timeouts timeouts = {total ? 880u : 2500u, CHTTP_H2_TEST_IDLE_MS};
        chttp_request_options options = {.connection_uri = uri, .authority = "timer.test",
            .target = "/paced", .method = CHTTP_METHOD_GET, .protocol = CHTTP_HTTP_2,
            .on_complete = chttp_h2_test_on_complete, .user = &results[0]};
        size_t completions;
        check_equal(chttp_async_client_submit_with_timeouts(&client, &options, &timeouts, &request), SALTS_OK);
        const uint64_t deadline = monotonic_ms() + CHTTP_H2_TEST_TIMEOUT_MS;
        while (results[0].count == 0u && monotonic_ms() < deadline)
          check_equal(chttp_async_client_poll(&client, 5u, &completions), SALTS_OK);
        check_equal(results[0].count, 1u);
        check_equal(results[0].statuses[0], total ? SALTS_ETIMEDOUT : SALTS_OK);
        if (total) check_equal(results[0].stages[0], "http-deadline");
        else check_equal(results[0].bodies[0], "okay");
        /* Let the peer finish its late DATA before orderly connection shutdown. */
        const uint64_t settle_until = monotonic_ms() + CHTTP_H2_TEST_PACE_MS;
        while (monotonic_ms() < settle_until)
          check_equal(chttp_async_client_poll(&client, 5u, &completions), SALTS_OK);
        check_equal(results[0].count, 1u);
      }
    }
  }

  group("READY H2 protocol leases") {
    static chttp_async_client client;
    static chttp_h2_test_completion results[4];
    static chttp_h2_test_socket listener;
    static chttp_h2_test_server server;
    static sync_thread_t thread;
    static char uri[64];

    before_each() {
      chttp_client_config config = chttp_h2_test_config();
      uint16_t port = 0u;
      int chars;
      client = (chttp_async_client){0};
      memset(results, 0, sizeof(results));
      server = (chttp_h2_test_server){0};
      listener = CHTTP_H2_TEST_INVALID_SOCKET;
      thread = NULL;
      config.network.connection_capacity = 1u;
      config.request_capacity = 2u;
      check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
      check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
      chars = snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port);
      check_true(chars > 0 && (size_t)chars < sizeof(uri));
      server.listener = listener;
      server.parse_until_close = 1;
      check_equal(sync_thread_create(&thread, chttp_h2_test_serve_until_client_goaway, &server),
                  SALTS_OK);
    }

    after_each() {
      if (client.impl != NULL) {
        check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
        check_equal(chttp_async_client_destroy(&client), SALTS_OK);
      }
      if (thread != NULL) {
        check_equal(sync_thread_join(&thread), SALTS_OK);
        sync_thread_destroy(&thread);
      }
      chttp_h2_test_close_socket(listener);
    }

    it("releases a canceled warm stream once while its sibling and later stream progress") {
      chttp_request requests[4] = {{0}};
      chttp_request rejected = {0};
      chttp_request_options options = {
          .connection_uri = uri, .authority = "pool.test", .target = "/warmup",
          .method = CHTTP_METHOD_GET, .protocol = CHTTP_HTTP_2,
          .on_complete = chttp_h2_test_on_complete, .user = &results[0]};
      size_t completions = 0u;
      uint64_t deadline;
      check_equal(chttp_async_client_submit(&client, &options, &requests[0]), SALTS_OK);
      deadline = monotonic_ms() + CHTTP_H2_TEST_TIMEOUT_MS;
      while (results[0].count == 0u && monotonic_ms() < deadline)
        check_equal(chttp_async_client_poll(&client, 5u, &completions), SALTS_OK);
      check_equal(results[0].count, (size_t)1u);
      check_equal(results[0].statuses[0], SALTS_OK);

      /* A completed response proves the shared connection has exchanged
       * SETTINGS. Both following requests acquire real streams from READY. */
      options.target = "/cancel-warm";
      options.user = &results[1];
      check_equal(chttp_async_client_submit(&client, &options, &requests[1]), SALTS_OK);
      options.target = "/sibling-warm";
      options.user = &results[2];
      check_equal(chttp_async_client_submit(&client, &options, &requests[2]), SALTS_OK);
      check_equal(chttp_async_client_submit(&client, &options, &rejected), SALTS_ENOBUFS);
      check_equal(rejected.slot, 0u);
      check_equal(chttp_async_request_cancel(&client, requests[0]), SALTS_ENOENT);
      check_equal(chttp_async_request_cancel(&client, requests[1]), SALTS_OK);
      deadline = monotonic_ms() + CHTTP_H2_TEST_TIMEOUT_MS;
      while ((results[1].count == 0u || results[2].count == 0u) &&
             monotonic_ms() < deadline)
        check_equal(chttp_async_client_poll(&client, 5u, &completions), SALTS_OK);
      check_equal(results[1].count, (size_t)1u);
      check_equal(results[1].statuses[0], SALTS_ECANCELED);
      check_equal(results[2].count, (size_t)1u);
      check_equal(results[2].statuses[0], SALTS_OK);
      options.target = "/after-release";
      options.user = &results[3];
      check_equal(chttp_async_client_submit(&client, &options, &requests[3]), SALTS_OK);
      check_equal(chttp_async_request_cancel(&client, requests[1]), SALTS_ENOENT);
      deadline = monotonic_ms() + CHTTP_H2_TEST_TIMEOUT_MS;
      while (results[3].count == 0u && monotonic_ms() < deadline)
        check_equal(chttp_async_client_poll(&client, 5u, &completions), SALTS_OK);
      check_equal(results[3].count, (size_t)1u);
      check_equal(results[3].statuses[0], SALTS_OK);
      check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
      check_equal(sync_thread_join(&thread), SALTS_OK);
      sync_thread_destroy(&thread);
      thread = NULL;
      check_equal(server.status, SALTS_OK);
      check_equal(server.accepted_connections, (size_t)1u);
      check_equal(server.received_goaway, 1);
      for (size_t index = 0u; index < 4u; ++index)
        check_equal(results[index].count, (size_t)1u);
    }
  }

  it("evicts an idle HTTP/2 origin when the physical pool is full") {
    chttp_async_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_server server = {0};
    chttp_h2_test_completion first_completion = {0};
    chttp_h2_test_completion second_completion = {0};
    sync_thread_t thread = NULL;
    chttp_request first = {0};
    chttp_request second = {0};
    chttp_request_options options;
    char uri[64];
    char authority[64];
    uint16_t port = 0u;
    size_t completions = 0u;
    size_t poll_count = 0u;
    int admission_status;
    config.network.connection_capacity = 1u;

    check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    server.expected_requests = 1u;
    server.parse_until_close = 1;
    check_equal(sync_thread_create(&thread, chttp_h2_test_serve_until_client_goaway, &server),
                SALTS_OK);
    options = (chttp_request_options){.connection_uri = uri,
                                      .authority = authority,
                                      .target = "/first-origin",
                                      .method = CHTTP_METHOD_GET,
                                      .on_complete = chttp_h2_test_on_complete,
                                      .user = &first_completion,
                                      .protocol = CHTTP_HTTP_2};

    check_equal(chttp_async_client_submit(&client, &options, &first), SALTS_OK);
    while (first_completion.count == 0u && poll_count++ < 20u)
      check_equal(chttp_async_client_poll(&client, 250u, &completions), SALTS_OK);
    check_equal(first_completion.count, 1u);
    check_equal(first_completion.statuses[0], SALTS_OK);

    options.authority = "alternate.example";
    options.target = "/second-origin";
    options.user = &second_completion;
    admission_status = chttp_async_client_submit(&client, &options, &second);
    check_equal(admission_status, SALTS_ENOBUFS);
    poll_count = 0u;
    while (admission_status == SALTS_ENOBUFS && poll_count++ < 20u) {
      check_equal(chttp_async_client_poll(&client, 50u, &completions), SALTS_OK);
      admission_status = chttp_async_client_submit(&client, &options, &second);
    }
    check_equal(admission_status, SALTS_OK);
    if (admission_status == SALTS_OK) {
      check_equal(chttp_async_request_cancel(&client, second), SALTS_OK);
      poll_count = 0u;
      while (second_completion.count == 0u && poll_count++ < 20u)
        check_equal(chttp_async_client_poll(&client, 50u, &completions), SALTS_OK);
      check_equal(second_completion.count, 1u);
      check_equal(second_completion.statuses[0], SALTS_ECANCELED);
    }
    check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(chttp_async_client_destroy(&client), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.status, SALTS_OK);
    check_equal(server.received_goaway, 1);
    check_equal(server.accepted_connections, 1u);
    chttp_h2_test_close_socket(listener);
  }

  it("evicts an idle HTTP/2 session before admitting HTTP/1") {
    chttp_async_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_server server = {0};
    chttp_h2_test_completion first_completion = {0};
    chttp_h2_test_completion second_completion = {0};
    sync_thread_t thread = NULL;
    chttp_request first = {0};
    chttp_request second = {0};
    chttp_request_options options;
    char uri[64];
    char authority[64];
    uint16_t port = 0u;
    size_t completions = 0u;
    size_t poll_count = 0u;
    int admission_status;
    config.network.connection_capacity = 1u;

    check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    server.expected_requests = 1u;
    server.parse_until_close = 1;
    check_equal(sync_thread_create(&thread, chttp_h2_test_serve_until_client_goaway, &server),
                SALTS_OK);
    options = (chttp_request_options){.connection_uri = uri,
                                      .authority = authority,
                                      .target = "/h2-first",
                                      .method = CHTTP_METHOD_GET,
                                      .on_complete = chttp_h2_test_on_complete,
                                      .user = &first_completion,
                                      .protocol = CHTTP_HTTP_2};

    check_equal(chttp_async_client_submit(&client, &options, &first), SALTS_OK);
    while (first_completion.count == 0u && poll_count++ < 20u)
      check_equal(chttp_async_client_poll(&client, 250u, &completions), SALTS_OK);
    check_equal(first_completion.count, 1u);
    check_equal(first_completion.statuses[0], SALTS_OK);

    options.target = "/h1-second";
    options.user = &second_completion;
    options.protocol = CHTTP_HTTP_1_1;
    admission_status = chttp_async_client_submit(&client, &options, &second);
    check_equal(admission_status, SALTS_ENOBUFS);
    poll_count = 0u;
    while (admission_status == SALTS_ENOBUFS && poll_count++ < 20u) {
      check_equal(chttp_async_client_poll(&client, 50u, &completions), SALTS_OK);
      admission_status = chttp_async_client_submit(&client, &options, &second);
    }
    check_equal(admission_status, SALTS_OK);
    if (admission_status == SALTS_OK) {
      check_equal(chttp_async_request_cancel(&client, second), SALTS_OK);
      poll_count = 0u;
      while (second_completion.count == 0u && poll_count++ < 20u)
        check_equal(chttp_async_client_poll(&client, 50u, &completions), SALTS_OK);
      check_equal(second_completion.count, 1u);
      check_equal(second_completion.statuses[0], SALTS_ECANCELED);
    }
    check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(chttp_async_client_destroy(&client), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.status, SALTS_OK);
    check_equal(server.received_goaway, 1);
    check_equal(server.accepted_connections, 1u);
    chttp_h2_test_close_socket(listener);
  }

  it("evicts an idle HTTP/1 connection before admitting HTTP/2") {
    chttp_async_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_server server = {0};
    chttp_h2_test_completion first_completion = {0};
    chttp_h2_test_completion second_completion = {0};
    sync_thread_t thread = NULL;
    chttp_request first = {0};
    chttp_request second = {0};
    chttp_request_options options;
    char uri[64];
    char authority[64];
    uint16_t port = 0u;
    size_t completions = 0u;
    size_t poll_count = 0u;
    int admission_status;
    config.network.connection_capacity = 1u;

    check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    check_equal(sync_thread_create(&thread, chttp_h1_test_serve_keep_alive_until_close, &server),
                SALTS_OK);
    options = (chttp_request_options){.connection_uri = uri,
                                      .authority = authority,
                                      .target = "/h1-first",
                                      .method = CHTTP_METHOD_GET,
                                      .on_complete = chttp_h2_test_on_complete,
                                      .user = &first_completion,
                                      .protocol = CHTTP_HTTP_1_1};

    check_equal(chttp_async_client_submit(&client, &options, &first), SALTS_OK);
    while (first_completion.count == 0u && poll_count++ < 20u)
      check_equal(chttp_async_client_poll(&client, 250u, &completions), SALTS_OK);
    check_equal(first_completion.count, 1u);
    check_equal(first_completion.statuses[0], SALTS_OK);

    options.target = "/h2-second";
    options.user = &second_completion;
    options.protocol = CHTTP_HTTP_2;
    admission_status = chttp_async_client_submit(&client, &options, &second);
    check_equal(admission_status, SALTS_ENOBUFS);
    poll_count = 0u;
    while (admission_status == SALTS_ENOBUFS && poll_count++ < 20u) {
      check_equal(chttp_async_client_poll(&client, 50u, &completions), SALTS_OK);
      admission_status = chttp_async_client_submit(&client, &options, &second);
    }
    check_equal(admission_status, SALTS_OK);
    if (admission_status == SALTS_OK) {
      check_equal(chttp_async_request_cancel(&client, second), SALTS_OK);
      poll_count = 0u;
      while (second_completion.count == 0u && poll_count++ < 20u)
        check_equal(chttp_async_client_poll(&client, 50u, &completions), SALTS_OK);
      check_equal(second_completion.count, 1u);
      check_equal(second_completion.statuses[0], SALTS_ECANCELED);
    }
    check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(chttp_async_client_destroy(&client), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.status, SALTS_OK);
    check_equal(server.accepted_connections, 1u);
    chttp_h2_test_close_socket(listener);
  }

  it("resets only the oversized response stream and preserves its sibling") {
    chttp_async_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_server server = {0};
    chttp_h2_test_completion first_completion = {0};
    chttp_h2_test_completion second_completion = {0};
    sync_thread_t thread = NULL;
    chttp_request first = {0};
    chttp_request second = {0};
    chttp_request_options options;
    char uri[64];
    char authority[64];
    uint16_t port = 0u;
    size_t completions = 0u;
    size_t poll_count = 0u;
    config.network.connection_capacity = 1u;
    config.max_response_body_bytes = 1u;

    check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    server.expected_requests = 2u;
    server.oversize_first_response = 1;
    check_equal(sync_thread_create(&thread, chttp_h2_test_serve, &server), SALTS_OK);
    options = (chttp_request_options){.connection_uri = uri,
                                      .authority = authority,
                                      .target = "/oversized",
                                      .method = CHTTP_METHOD_GET,
                                      .on_complete = chttp_h2_test_on_complete,
                                      .user = &first_completion,
                                      .protocol = CHTTP_HTTP_2};

    check_equal(chttp_async_client_submit(&client, &options, &first), SALTS_OK);
    options.target = "/sibling-empty";
    options.user = &second_completion;
    check_equal(chttp_async_client_submit(&client, &options, &second), SALTS_OK);
    while ((first_completion.count == 0u || second_completion.count == 0u) && poll_count++ < 20u)
      check_equal(chttp_async_client_poll(&client, 250u, &completions), SALTS_OK);

    check_equal(first_completion.count, 1u);
    check_equal(first_completion.statuses[0], SALTS_EMSGSIZE);
    check_equal(second_completion.count, 1u);
    check_equal(second_completion.statuses[0], SALTS_OK);
    check_equal(second_completion.response_statuses[0], 200u);
    check_equal(second_completion.bodies[0], "");
    check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(chttp_async_client_destroy(&client), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.status, SALTS_OK);
    check_equal(server.request_count, 2u);
    check_equal(server.accepted_connections, 1u);
    chttp_h2_test_close_socket(listener);
  }

  it("resets only a semantically invalid response stream and preserves its sibling") {
    chttp_async_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_server server = {0};
    chttp_h2_test_completion first_completion = {0};
    chttp_h2_test_completion second_completion = {0};
    sync_thread_t thread = NULL;
    chttp_request first = {0};
    chttp_request second = {0};
    chttp_request_options options;
    char uri[64];
    char authority[64];
    uint16_t port = 0u;
    size_t completions = 0u;
    size_t poll_count = 0u;
    config.network.connection_capacity = 1u;

    check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    server.expected_requests = 2u;
    server.invalid_first_header = 1;
    check_equal(sync_thread_create(&thread, chttp_h2_test_serve, &server), SALTS_OK);
    options = (chttp_request_options){.connection_uri = uri,
                                      .authority = authority,
                                      .target = "/invalid-response",
                                      .method = CHTTP_METHOD_GET,
                                      .on_complete = chttp_h2_test_on_complete,
                                      .user = &first_completion,
                                      .protocol = CHTTP_HTTP_2};

    check_equal(chttp_async_client_submit(&client, &options, &first), SALTS_OK);
    options.target = "/valid-sibling";
    options.user = &second_completion;
    check_equal(chttp_async_client_submit(&client, &options, &second), SALTS_OK);
    while ((first_completion.count == 0u || second_completion.count == 0u) && poll_count++ < 20u)
      check_equal(chttp_async_client_poll(&client, 250u, &completions), SALTS_OK);

    check_equal(first_completion.count, 1u);
    check_equal(first_completion.statuses[0], SALTS_EPROTO);
    check_equal(second_completion.count, 1u);
    check_equal(second_completion.statuses[0], SALTS_OK);
    check_equal(second_completion.response_statuses[0], 200u);
    check_equal(second_completion.bodies[0], "ok");
    check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(chttp_async_client_destroy(&client), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.status, SALTS_OK);
    check_equal(server.request_count, 2u);
    check_equal(server.accepted_connections, 1u);
    chttp_h2_test_close_socket(listener);
  }

  it("completes stream cancellation later without closing the client") {
    chttp_async_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_completion completion = {0};
    chttp_request request = {0};
    chttp_request_options options;
    char uri[64];
    char authority[64];
    uint16_t port = 0u;
    size_t completions = 0u;

    check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    options = (chttp_request_options){.connection_uri = uri,
                                      .authority = authority,
                                      .target = "/cancel",
                                      .method = CHTTP_METHOD_GET,
                                      .on_complete = chttp_h2_test_on_complete,
                                      .user = &completion,
                                      .protocol = CHTTP_HTTP_2};

    check_equal(chttp_async_client_submit(&client, &options, &request), SALTS_OK);
    check_equal(chttp_async_request_cancel(&client, request), SALTS_OK);
    check_equal(completion.count, 0u);
    check_equal(chttp_async_client_poll(&client, 0u, &completions), SALTS_OK);
    check_equal(completions, 1u);
    check_equal(completion.count, 1u);
    check_equal(completion.statuses[0], SALTS_ECANCELED);
    check_equal(chttp_async_request_cancel(&client, request), SALTS_ENOENT);
    check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(chttp_async_client_destroy(&client), SALTS_OK);
    chttp_h2_test_close_socket(listener);
  }

  it("opens another pooled session when the peer stream limit is full") {
    chttp_h2_pool_server server = {0};
    chttp_h2_test_completion completion = {0};
    chttp_async_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_socket unblocker = CHTTP_H2_TEST_INVALID_SOCKET;
    sync_thread_t thread = NULL;
    chttp_request first = {0};
    chttp_request second = {0};
    chttp_request_options options;
    uint16_t port = 0u;
    char uri[64];
    char authority[64];
    size_t completions = 0u;
    size_t poll_count = 0u;
    int second_status;

    atomic_init(&server.first_settings_acked, 0);
    check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    check_equal(sync_thread_create(&thread, chttp_h2_pool_server_run, &server), SALTS_OK);
    options = (chttp_request_options){.connection_uri = uri,
                                      .authority = authority,
                                      .target = "/limited-first",
                                      .method = CHTTP_METHOD_GET,
                                      .on_complete = chttp_h2_test_on_complete,
                                      .user = &completion,
                                      .protocol = CHTTP_HTTP_2};

    check_equal(chttp_async_client_submit(&client, &options, &first), SALTS_OK);
    while (atomic_load_explicit(&server.first_settings_acked, memory_order_acquire) == 0 &&
           poll_count++ < 20u)
      check_equal(chttp_async_client_poll(&client, 250u, &completions), SALTS_OK);
    check_equal(atomic_load_explicit(&server.first_settings_acked, memory_order_acquire), 1);
    options.target = "/limited-second";
    second_status = chttp_async_client_submit(&client, &options, &second);
    check_equal(second_status, SALTS_OK);
    if (second_status == SALTS_OK) {
      while (completion.count < 2u && poll_count++ < 40u)
        check_equal(chttp_async_client_poll(&client, 250u, &completions), SALTS_OK);
    } else {
      unblocker = chttp_h2_test_connect_port(port);
      chttp_h2_test_close_socket(unblocker);
      unblocker = CHTTP_H2_TEST_INVALID_SOCKET;
    }

    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(chttp_async_client_destroy(&client), SALTS_OK);
    if (second_status == SALTS_OK) {
      check_equal(completion.count, 2u);
      check_equal(completion.statuses[0], SALTS_OK);
      check_equal(completion.statuses[1], SALTS_OK);
      check_equal(server.status, SALTS_OK);
      check_equal(server.accepted_connections, 2u);
      check_equal(server.paths[0], "/limited-first");
      check_equal(server.paths[1], "/limited-second");
    }
    chttp_h2_test_close_socket(unblocker);
    chttp_h2_test_close_socket(listener);
  }

  it("keeps a sibling stream alive when a canceled response was already in flight") {
    chttp_h2_test_server server = {0};
    chttp_h2_test_completion completion = {0};
    chttp_async_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    sync_thread_t thread = NULL;
    chttp_request first = {0};
    chttp_request second = {0};
    chttp_request_options options;
    uint16_t port = 0u;
    char uri[64];
    char authority[64];
    size_t completions = 0u;
    size_t poll_count = 0u;

    check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    server.expected_requests = 2u;
    check_equal(sync_thread_create(&thread, chttp_h2_test_serve, &server), SALTS_OK);
    options = (chttp_request_options){.connection_uri = uri,
                                      .authority = authority,
                                      .target = "/cancel-in-flight",
                                      .method = CHTTP_METHOD_GET,
                                      .on_complete = chttp_h2_test_on_complete,
                                      .user = &completion,
                                      .protocol = CHTTP_HTTP_2};

    check_equal(chttp_async_client_submit(&client, &options, &first), SALTS_OK);
    check_equal(chttp_async_request_cancel(&client, first), SALTS_OK);
    options.target = "/sibling";
    check_equal(chttp_async_client_submit(&client, &options, &second), SALTS_OK);
    while (completion.count < 2u && poll_count++ < 20u)
      check_equal(chttp_async_client_poll(&client, 250u, &completions), SALTS_OK);

    check_equal(completion.count, 2u);
    check_equal(completion.statuses[0], SALTS_ECANCELED);
    check_equal(completion.statuses[1], SALTS_OK);
    check_equal(completion.response_statuses[1], 200u);
    check_equal(completion.bodies[1], "ok");
    check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(chttp_async_client_destroy(&client), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.status, SALTS_OK);
    check_equal(server.request_count, 2u);
    check_equal(server.accepted_connections, 1u);
    chttp_h2_test_close_socket(listener);
  }

  it("rejects HTTP/2 admission when its explicit parser bound is too small") {
    chttp_async_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_completion completion = {0};
    chttp_request request = {0};
    const chttp_request_options options = {.connection_uri = "tcp://127.0.0.1:1",
                                           .authority = "127.0.0.1:1",
                                           .target = "/invalid-limit",
                                           .method = CHTTP_METHOD_GET,
                                           .on_complete = chttp_h2_test_on_complete,
                                           .user = &completion,
                                           .protocol = CHTTP_HTTP_2};
    config.h2_input_buffer_bytes = 16u * 1024u;

    check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_async_client_submit(&client, &options, &request), SALTS_EMSGSIZE);
    check_equal(request.slot, 0u);
    check_equal(completion.count, 0u);
    check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(chttp_async_client_destroy(&client), SALTS_OK);
  }

  it("rejects malformed request fields and generated-header overflow before admission") {
    static const chttp_header invalid_te[] = {{"te", "gzip"}};
    const chttp_body_source invalid_source = {.read = chttp_h2_test_source_read,
                                              .content_length_known = 2};
    chttp_async_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_completion completion = {0};
    chttp_request request = {0};
    chttp_request_options options = {.connection_uri = "tcp://127.0.0.1:1",
                                     .authority = "localhost",
                                     .target = "/request-validation",
                                     .method = CHTTP_METHOD_GET,
                                     .headers = invalid_te,
                                     .header_count = 1u,
                                     .on_complete = chttp_h2_test_on_complete,
                                     .user = &completion,
                                     .protocol = CHTTP_HTTP_2};
    int status;

    check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
    status = chttp_async_client_submit(&client, &options, &request);
    check_equal(status, SALTS_EINVAL);
    if (status == SALTS_OK) check_equal(chttp_async_request_cancel(&client, request), SALTS_OK);
    options.headers = NULL;
    options.header_count = 0u;
    options.body_source = &invalid_source;
    request = (chttp_request){0};
    status = chttp_async_client_submit(&client, &options, &request);
    check_equal(status, SALTS_EINVAL);
    if (status == SALTS_OK) check_equal(chttp_async_request_cancel(&client, request), SALTS_OK);
    options.body_source = NULL;
    config.max_header_bytes = 128u;
    check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(chttp_async_client_destroy(&client), SALTS_OK);
    check_equal(chttp_async_client_init(&client, &config), SALTS_OK);
    request = (chttp_request){0};
    status = chttp_async_client_submit(&client, &options, &request);
    check_equal(status, SALTS_EMSGSIZE);
    if (status == SALTS_OK) check_equal(chttp_async_request_cancel(&client, request), SALTS_OK);
    check_equal(chttp_async_client_stop(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(chttp_async_client_destroy(&client), SALTS_OK);
  }

  it("recovers a blocking client after an HTTP/2 request deadline") {
    chttp_client client = {0};
    cnet_client socket_guard = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_server server = {0};
    sync_thread_t thread = NULL;
    chttp_response response = {0};
    chttp_error error = {0};
    chttp_options options;
    char uri[64];
    char authority[64];
    uint16_t port = 0u;
    int recovery_status;

    check_equal(chttp_client_init(&client, &config), SALTS_OK);
    check_equal(cnet_client_init(&socket_guard, &config.network), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    server.expected_requests = 1u;
    check_equal(sync_thread_create(&thread, chttp_h2_test_serve_after_timeout, &server), SALTS_OK);
    options = (chttp_options){.connection_uri = uri,
                              .authority = authority,
                              .target = "/timeout",
                              .timeout_ms = CHTTP_H2_TEST_DEADLINE_MS,
                              .protocol = CHTTP_HTTP_2};

    check_equal(chttp_get(&client, &options, &response, &error), SALTS_ETIMEDOUT);
    check_equal(error.status, SALTS_ETIMEDOUT);
    check_equal(error.stage, "request-deadline");
    options.target = "/after-timeout";
    options.timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS;
    recovery_status = chttp_get(&client, &options, &response, &error);
    check_equal(chttp_client_destroy(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.accepted_connections, 2u);
    check_equal(server.paths[0], "/after-timeout");
    check_equal(server.status, SALTS_OK);
    check_equal(recovery_status, SALTS_OK);
    check_equal(response.status_code, 200u);
    check_equal(response.body, "ok", 2u);
    chttp_response_destroy(&response);
    chttp_h2_test_close_socket(listener);
    check_equal(cnet_client_stop(&socket_guard, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(cnet_client_destroy(&socket_guard), SALTS_OK);
  }

  it("negotiates exact h2 ALPN and exchanges HTTP/2 over TLS") {
    static const char *h2[] = {"h2"};
    chttp_h2_tls_server server = {0};
    chttp_client client = {0};
    chttp_tls_profile profile = {0};
    chttp_client_config client_config = chttp_h2_test_config();
    cnet_client_config server_network = client_config.network;
    cnet_listener_config listener_config;
    cnet_tls_server_config server_tls;
    cnet_tls_client_config client_tls;
    sync_thread_t thread = NULL;
    chttp_response response = {0};
    chttp_error error = {0};
    chttp_options options;
    char *cert_path = tt_make_temp_file("chttp-h2-cert", ".pem");
    char *key_path = tt_make_temp_file("chttp-h2-key", ".pem");
    char *ca_path = tt_make_temp_file("chttp-test-ca", ".pem");
    char uri[64];
    uint16_t port = 0u;

    check_not_null(cert_path);
    check_not_null(key_path);
    check_not_null(ca_path);
    check_equal(tt_write_file(cert_path, CHTTP_TLS_TEST_CERTIFICATE,
                              sizeof(CHTTP_TLS_TEST_CERTIFICATE) - 1u),
                0);
    check_equal(tt_write_file(key_path, CHTTP_TLS_TEST_KEY, sizeof(CHTTP_TLS_TEST_KEY) - 1u), 0);
    check_equal(tt_write_file(ca_path, CHTTP_TLS_TEST_CA_CERTIFICATE,
                              sizeof(CHTTP_TLS_TEST_CA_CERTIFICATE) - 1u),
                0);
    client_config.network.tls_io_buffer_bytes = CNET_TLS_MIN_IO_BUFFER_BYTES;
    client_config.network.tls_handshake_timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS;
    server_network.tls_io_buffer_bytes = CNET_TLS_MIN_IO_BUFFER_BYTES;
    server_network.tls_handshake_timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS;
    listener_config = (cnet_listener_config){
        .backend = chttp_h2_test_backend(), .host = "127.0.0.1", .port = 0u, .backlog = 2u};
    server_tls = (cnet_tls_server_config){.size = sizeof(server_tls),
                                          .cert_file = cert_path,
                                          .key_file = key_path,
                                          .client_auth = CNET_TLS_CLIENT_AUTH_NONE,
                                          .alpn_protocols = h2,
                                          .alpn_protocol_count = 1u};
    client_tls = (cnet_tls_client_config){.size = sizeof(client_tls),
                                          .ca_file = ca_path,
                                          .server_name = "localhost",
                                          .alpn_protocols = h2,
                                          .alpn_protocol_count = 1u};

    server.network_config = server_network;
    check_equal(cnet_listener_init(&server.listener, &listener_config), SALTS_OK);
    check_equal(cnet_tls_server_init(&server.tls, &server_tls), SALTS_OK);
    check_equal(cnet_listener_port(&server.listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tls://127.0.0.1:%u", (unsigned int)port), 0);
    check_equal(chttp_tls_profile_init(&profile, &client_tls), SALTS_OK);
    check_equal(chttp_client_init(&client, &client_config), SALTS_OK);
    check_equal(sync_thread_create(&thread, chttp_h2_tls_server_run, &server), SALTS_OK);
    options = (chttp_options){.connection_uri = uri,
                              .authority = "localhost",
                              .target = "/tls-h2",
                              .timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS,
                              .tls = &profile,
                              .protocol = CHTTP_HTTP_2};

    const int request_status = chttp_get(&client, &options, &response, &error);
    check_equal(chttp_tls_profile_destroy(&profile), SALTS_OK);
    check_equal(chttp_client_destroy(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.status, SALTS_OK);
    check_equal(server.connected, 1);
    check_equal(server.response_submitted, 1);
    check_equal(request_status, SALTS_OK);
    check_equal(response.http_major, 2u);
    check_equal(response.status_code, 200u);
    check_equal(chttp_response_header(&response, "x-transport"), "tls-h2");
    check_equal(response.body, "tls", 3u);
    chttp_response_destroy(&response);
    check_equal(tt_remove_file(cert_path), 0);
    check_equal(tt_remove_file(key_path), 0);
    check_equal(tt_remove_file(ca_path), 0);
    free(cert_path);
    free(key_path);
    free(ca_path);
  }

  it("rejects a response whose content-length disagrees with DATA") {
    chttp_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_server server = {0};
    sync_thread_t thread = NULL;
    chttp_response response = {0};
    chttp_error error = {0};
    chttp_options options;
    char uri[64];
    char authority[64];
    uint16_t port = 0u;

    check_equal(chttp_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    server.expected_requests = 1u;
    server.invalid_content_length = 1;
    check_equal(sync_thread_create(&thread, chttp_h2_test_serve, &server), SALTS_OK);
    options = (chttp_options){.connection_uri = uri,
                              .authority = authority,
                              .target = "/bad-length",
                              .timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS,
                              .protocol = CHTTP_HTTP_2};

    check_equal(chttp_get(&client, &options, &response, &error), SALTS_EPROTO);
    check_equal(error.status, SALTS_EPROTO);
    check_null(response.body);
    check_equal(chttp_client_destroy(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.status, SALTS_OK);
    chttp_h2_test_close_socket(listener);
  }

  it("rejects a response header name that is not a lowercase token") {
    chttp_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_server server = {0};
    sync_thread_t thread = NULL;
    chttp_options options;
    chttp_response response = {0};
    chttp_error error = {0};
    char uri[64];
    char authority[64];
    uint16_t port = 0u;

    check_equal(chttp_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    server.expected_requests = 1u;
    server.invalid_header_name = 1;
    check_equal(sync_thread_create(&thread, chttp_h2_test_serve, &server), SALTS_OK);
    options = (chttp_options){.connection_uri = uri,
                              .authority = authority,
                              .target = "/bad-header-name",
                              .timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS,
                              .protocol = CHTTP_HTTP_2};

    check_equal(chttp_get(&client, &options, &response, &error), SALTS_EPROTO);
    check_equal(error.status, SALTS_EPROTO);
    check_null(response.body);
    check_equal(chttp_client_destroy(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.status, SALTS_OK);
    chttp_h2_test_close_socket(listener);
  }

  it("replaces a drained GOAWAY session for the next request") {
    chttp_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_server server = {0};
    sync_thread_t thread = NULL;
    chttp_response response = {0};
    chttp_error error = {0};
    chttp_options options;
    char uri[64];
    char authority[64];
    uint16_t port = 0u;

    check_equal(chttp_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    server.expected_requests = 2u;
    server.goaway_responses = 1u;
    server.empty_responses = 1;
    check_equal(sync_thread_create(&thread, chttp_h2_test_serve_goaway, &server), SALTS_OK);
    options = (chttp_options){.connection_uri = uri,
                              .authority = authority,
                              .target = "/before-goaway",
                              .timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS,
                              .protocol = CHTTP_HTTP_2};

    check_equal(chttp_get(&client, &options, &response, &error), SALTS_OK);
    chttp_response_destroy(&response);
    options.target = "/after-goaway";
    check_equal(chttp_get(&client, &options, &response, &error), SALTS_OK);
    check_equal(response.status_code, 200u);
    chttp_response_destroy(&response);
    check_equal(chttp_client_destroy(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.status, SALTS_OK);
    check_equal(server.request_count, 2u);
    check_equal(server.accepted_connections, 2u);
    check_equal(server.paths[0], "/before-goaway");
    check_equal(server.paths[1], "/after-goaway");
    chttp_h2_test_close_socket(listener);
  }

  it("rejects a trailer block that does not end the response stream") {
    chttp_client client = {0};
    chttp_client_config config = chttp_h2_test_config();
    chttp_h2_test_socket listener = CHTTP_H2_TEST_INVALID_SOCKET;
    chttp_h2_test_server server = {0};
    sync_thread_t thread = NULL;
    chttp_options options;
    chttp_response response = {0};
    chttp_error error = {0};
    char uri[64];
    char authority[64];
    uint16_t port = 0u;

    check_equal(chttp_client_init(&client, &config), SALTS_OK);
    check_equal(chttp_h2_test_listener(&listener, &port), SALTS_OK);
    check_greater(snprintf(uri, sizeof(uri), "tcp://127.0.0.1:%u", (unsigned int)port), 0);
    check_greater(snprintf(authority, sizeof(authority), "127.0.0.1:%u", (unsigned int)port), 0);
    server.listener = listener;
    server.expected_requests = 1u;
    server.invalid_trailers = 1;
    check_equal(sync_thread_create(&thread, chttp_h2_test_serve, &server), SALTS_OK);
    options = (chttp_options){.connection_uri = uri,
                              .authority = authority,
                              .target = "/bad-trailers",
                              .timeout_ms = CHTTP_H2_TEST_TIMEOUT_MS,
                              .protocol = CHTTP_HTTP_2};

    check_equal(chttp_get(&client, &options, &response, &error), SALTS_EPROTO);
    check_equal(error.status, SALTS_EPROTO);
    check_null(response.body);
    check_equal(chttp_client_destroy(&client, CHTTP_H2_TEST_TIMEOUT_MS), SALTS_OK);
    check_equal(sync_thread_join(&thread), SALTS_OK);
    sync_thread_destroy(&thread);
    check_equal(server.status, SALTS_OK);
    chttp_h2_test_close_socket(listener);
  }
}
