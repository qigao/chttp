#include "chttp_server_engine.h"
#ifndef CHTTP_SERVER_RUNTIME_H
#define CHTTP_SERVER_RUNTIME_H

#include "chttp_file_transfer.h"
#include "chttp_server_internal.h"

#include <cnet/websocket.h>
#include <cnet/manager.h>
#include <cnet/handoff.h>
#include <cnet/owner_placement.h>
#include <threads/threads.h>
#include <memory/buffer.h>

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

enum {
  CHTTP_SERVER_ERROR_RESPONSE_BYTES = 256,
  CHTTP_SERVER_COOKIE_NAME_BYTES = 64,
  CHTTP_SERVER_GENERATED_RESPONSE_BYTES = 256,
  CHTTP_SERVER_H2_DRAIN_ACK_GRACE_SLICES = 64,
  CHTTP_SERVER_DEFAULT_STREAM_CHUNK_BYTES = 64 * 1024,
  CHTTP_SERVER_CHUNK_PREFIX_RESERVE = 32,
  CHTTP_SERVER_CHUNK_TRAILER_BYTES = 2
};

#define CHTTP_SERVER_CONTINUE_RESPONSE "HTTP/1.1 100 Continue\r\n\r\n"
typedef struct chttp_server_impl chttp_server_impl;
typedef struct chttp_server_owner_lane chttp_server_owner_lane;

enum { CHTTP_SERVER_GENERATED_HEADER_COUNT = 3 };
typedef struct chttp_server_connection chttp_server_connection;
typedef struct chttp_server_request_state chttp_server_request_state;
typedef struct chttp_h2_server_connection chttp_h2_server_connection;
typedef struct chttp_server_deferred_target chttp_server_deferred_target;

extern SALTS_THREAD_LOCAL chttp_server_impl *chttp_active_callback_server;

void chttp_server_deadline_start(chttp_server_request_state *state, uint32_t budget_ms);
bool chttp_server_deadline_expired(const chttp_server_request_state *state);
int chttp_server_request_rejection_response(chttp_server_request_state *state);

int chttp_server_response_append_vary(chttp_server_response *response, const char *fields);

typedef enum chttp_server_wire_protocol {
  CHTTP_SERVER_WIRE_UNKNOWN = 0,
  CHTTP_SERVER_WIRE_HTTP_1_1,
  CHTTP_SERVER_WIRE_HTTP_2
} chttp_server_wire_protocol;

typedef struct chttp_server_route_record {
  const cmeta_function_desc *operation;
  chttp_method method;
  char *path;
  chttp_server_middleware *middleware;
  size_t middleware_count;
  size_t param_count;
  chttp_server_handler_fn handler;
  void *user;
  chttp_server_body_open_fn body_open;
  chttp_server_body_close_fn body_close;
  int (*worker_body_open)(void *, const chttp_server_request_view *, chttp_server_response *, chttp_body_sink *);
  int (*worker_body_poll)(void *);
  size_t worker_body_chunk_bytes;
  chttp_jwt_bearer_validator *jwt_bearer_validator;
  chttp_websocket_open_fn websocket_open;
  chttp_websocket_event_fn websocket_event;
  size_t websocket_max_frame_bytes;
  size_t websocket_max_message_bytes;
  size_t websocket_max_buffered_input_bytes;
  void *websocket_user;
  bool websocket;
  bool worker_websocket;
  bool dynamic;
} chttp_server_route_record;

#include "chttp_websocket_server_internal.h"

typedef struct chttp_server_response_builder {
  chttp_server_request_state *request_state;
  chttp_server_impl *server;
  chttp_server_connection *connection;
  chttp_server_deferred_target *deferred_target;
  const chttp_server_request_view *request;
  chttp_header *headers;
  char *header_storage;
  unsigned char *body;
  mem_buffer_t *retained_body;
  size_t header_capacity;
  size_t header_storage_capacity;
  size_t body_capacity;
  size_t body_limit;
  size_t source_capacity;
  size_t header_count;
  size_t header_storage_used;
  size_t header_wire_bytes;
  size_t body_size;
  size_t source_transferred;
  unsigned int status_code;
  chttp_body_source body_source;
  void (*source_cleanup)(void *user, int status);
  void *source_cleanup_user;
  chttp_file_transfer *file_transfer;
  bool (*worker_source_ready)(void *);
  bool replied;
  bool source_enabled;
  bool deferred;
} chttp_server_response_builder;

typedef struct chttp_session_entry {
  char *key;
  char *value;
  bool used;
} chttp_session_entry;

typedef struct chttp_session_record {
  char id[33];
  chttp_session_entry *entries;
  uint64_t expires_at_ms;
  uint32_t generation;
  bool used;
  size_t worker_pins;
} chttp_session_record;

typedef struct chttp_session_context {
  chttp_server_impl *server;
  chttp_session_record *record;
  chttp_session_entry *snapshot_entries;
  char *snapshot_keys;
  char *snapshot_values;
  char id[33];
  uint32_t record_generation;
  bool presented;
  bool created;
  bool invalidated;
  bool dirty;
  bool staged;
  bool staged_exists;
  bool staged_regenerate;
  bool sealed;
} chttp_session_context;

struct chttp_server_request_state {
  chttp_server_response_terminal *terminal;
  chttp_session_work *session_work;
  chttp_server_impl *server;
  chttp_server_response_builder response_builder;
  chttp_server_response response;
  chttp_server_param *params;
  char *param_storage;
  size_t param_storage_capacity;
  size_t param_storage_used;
  size_t param_count;
  chttp_session session;
  chttp_session_context session_context;
  void *jwt_owner;
  chttp_jwt_claims_view jwt_claims;
  chttp_server_route_record *admitted_route;
  unsigned int admitted_allowed_methods;
  unsigned int admitted_fallback_status;
  bool admission_complete;
  bool admission_rejected;
  chttp_server_admission_result admission_result;
  uint64_t deadline_ms;
  chttp_server_route_record *body_route;
  chttp_body_sink body_sink;
  void *body_sink_user;
  bool body_sink_open;
  bool body_was_streamed;
  bool body_waiting;
};

typedef struct chttp_server_chain {
  chttp_server_impl *server;
  chttp_server_request_state *request_state;
  const chttp_server_request_view *request;
  chttp_server_response *response;
  chttp_server_route_record *route;
  unsigned int fallback_status;
  unsigned int allowed_methods;
  chttp_server_handler_fn terminal;
  void *terminal_user;
} chttp_server_chain;

typedef enum chttp_server_pending_action {
  CHTTP_SERVER_PENDING_NONE = 0,
  CHTTP_SERVER_PENDING_RECEIVE,
  CHTTP_SERVER_PENDING_SEND,
  CHTTP_SERVER_PENDING_CLOSE
} chttp_server_pending_action;

typedef enum chttp_server_deferred_state {
  CHTTP_SERVER_DEFERRED_IDLE = 0,
  CHTTP_SERVER_DEFERRED_PENDING,
  CHTTP_SERVER_DEFERRED_WRITING,
  CHTTP_SERVER_DEFERRED_READY,
  CHTTP_SERVER_DEFERRED_CANCELED
} chttp_server_deferred_state;

#define CHTTP_SERVER_DEFERRED_TOKEN_STATE_BITS 32u

static inline uint_fast64_t chttp_server_deferred_token(uint32_t generation,
                                                        chttp_server_deferred_state state) {
  return ((uint_fast64_t)generation << CHTTP_SERVER_DEFERRED_TOKEN_STATE_BITS) |
         (uint_fast64_t)(uint32_t)state;
}

static inline uint32_t chttp_server_deferred_token_generation(uint_fast64_t token) {
  return (uint32_t)(token >> CHTTP_SERVER_DEFERRED_TOKEN_STATE_BITS);
}

static inline chttp_server_deferred_state chttp_server_deferred_token_state(uint_fast64_t token) {
  return (chttp_server_deferred_state)(uint32_t)token;
}

static inline int chttp_server_deferred_claim(atomic_uint_fast64_t *token, uint32_t generation) {
  uint_fast64_t expected = chttp_server_deferred_token(generation, CHTTP_SERVER_DEFERRED_PENDING);
  if (atomic_compare_exchange_strong_explicit(
          token, &expected, chttp_server_deferred_token(generation, CHTTP_SERVER_DEFERRED_WRITING),
          memory_order_acq_rel, memory_order_acquire))
    return SALTS_OK;
  return chttp_server_deferred_token_generation(expected) != generation ||
                 chttp_server_deferred_token_state(expected) == CHTTP_SERVER_DEFERRED_IDLE
             ? SALTS_ENOENT
             : SALTS_EALREADY;
}

typedef enum chttp_server_deferred_kind {
  CHTTP_SERVER_DEFERRED_HTTP_1_1 = 1,
  CHTTP_SERVER_DEFERRED_HTTP_2
} chttp_server_deferred_kind;

struct chttp_server_deferred_target {
  chttp_server_impl *server;
  chttp_server_connection *connection;
  chttp_server_request_state *request_state;
  chttp_server_response_builder *response_builder;
  chttp_server_response *response;
  atomic_uint_fast64_t *token;
  chttp_server_request_view request;
  chttp_server_deferred_kind kind;
  chttp_server_deferred_file file;
  bool admission;
  bool websocket, websocket_accept;
  atomic_bool admission_canceled;
  int admission_status;
  chttp_server_admission_result admission_result;
};
int chttp_server_deferred_file_prepare(chttp_server_deferred_target *);
bool chttp_server_admission_abandon(chttp_server_deferred_target *);
int chttp_server_request_admission_apply(chttp_server_request_state *, int,
    const chttp_server_admission_result *);

typedef enum chttp_server_websocket_command_kind {
  CHTTP_SERVER_WEBSOCKET_COMMAND_TEXT = 1,
  CHTTP_SERVER_WEBSOCKET_COMMAND_BINARY,
  CHTTP_SERVER_WEBSOCKET_COMMAND_PING,
  CHTTP_SERVER_WEBSOCKET_COMMAND_PONG,
  CHTTP_SERVER_WEBSOCKET_COMMAND_CLOSE
} chttp_server_websocket_command_kind;

typedef enum chttp_server_owner_runtime_state {
  CHTTP_SERVER_OWNER_RUNTIME_IDLE = 0,
  CHTTP_SERVER_OWNER_RUNTIME_STARTING,
  CHTTP_SERVER_OWNER_RUNTIME_READY,
  CHTTP_SERVER_OWNER_RUNTIME_STOPPING,
  CHTTP_SERVER_OWNER_RUNTIME_DONE
} chttp_server_owner_runtime_state;

typedef struct chttp_server_websocket_profile {
  _Atomic uint64_t commands;
  _Atomic uint64_t bytes;
  _Atomic uint64_t failed_commands;
  _Atomic uint64_t copy_ns;
  _Atomic uint64_t enqueue_ns;
  _Atomic uint64_t wake_ns;
  _Atomic uint64_t queue_residence_ns;
  _Atomic uint64_t send_admission_ns;
  _Atomic uint64_t send_completion_samples;
  _Atomic uint64_t send_completion_ns;
  _Atomic uint64_t max_queue_residence_ns;
  _Atomic uint64_t max_send_admission_ns;
  _Atomic uint64_t max_send_completion_ns;
} chttp_server_websocket_profile;

typedef struct chttp_server_websocket_command {
  chttp_server_websocket_session session;
  unsigned char *data;
  chttp_server_websocket_profile *profile;
  uint64_t profile_enqueued_ns;
  uint64_t profile_send_ns;
  size_t size;
  uint16_t close_code;
  chttp_server_websocket_command_kind kind;
  bool profile_residence_recorded;
} chttp_server_websocket_command;

struct chttp_server_connection {
  chttp_server_impl *server;
  chttp_server_owner_lane *owner;
  uint32_t server_slot;
  uint32_t server_generation;
  cnet_connection handle;
  cnet_managed_connection managed;
  /* Intrusive owner-only retirement set; storage is bounded by connection slots. */
  chttp_server_connection *manager_retired_next;
  bool manager_retired;
  chttp_server_parser parser;
  chttp_server_request_state request_state;
  chttp_server_response_builder deferred_builder;
  chttp_server_response deferred_response;
  chttp_server_deferred_target deferred_target;
  chttp_h2_server_connection *h2;
  chttp_server_websocket_peer websocket_peer;
  chttp_server_websocket_peer *websocket_registry; /* server mutex */
  unsigned char *websocket_upgrade_input;
  size_t websocket_upgrade_input_capacity;
  size_t websocket_upgrade_input_size;
  unsigned char *outbound;
  mem_buffer_t *outbound_retained;
  size_t outbound_capacity;
  size_t outbound_size;
  size_t retained_response_sg_body_size;
  uint64_t h2_close_after_ms;
  unsigned char protocol_prefix[24];
  size_t protocol_prefix_size;
  chttp_server_wire_protocol wire_protocol;
  cnet_stream_peer peer;
  char peer_certificate_sha256[CNET_TLS_PEER_CERTIFICATE_SHA256_CAPACITY];
  atomic_uint_fast64_t deferred_token;
  bool active;
  bool connected;
  bool writing;
  bool close_after_write;
  bool response_streaming;
  chttp_server_response_builder *stream_builder; /* Owner's active source. */
  bool response_source_chunked;
  bool response_close_after_stream;
  bool deferred_disconnected;
  bool deferred_response_writing;
  bool retained_response_paused;
  chttp_server_websocket_profile *websocket_send_profile;
  uint64_t websocket_send_started_ns;
  bool retained_response_sg;
  cnet_handoff_ticket owner_ticket;
  chttp_server_pending_action pending_action;
};

struct chttp_server_owner_lane {
  chttp_server_impl *server;
  cnet_client *network;
  cnet_client network_storage;
  cnet_manager manager;
  chttp_server_connection *manager_retired;
  sync_thread_t thread;
  chttp_server_websocket_command *websocket_commands;
  chttp_server_websocket_command *websocket_pending;
  chttp_server_websocket_peer *websocket_abort_head, *websocket_abort_tail;
  cflow_io_file_runtime file_runtime;
  chttp_file_transfer **file_transfers;
  cnet_handoff handoff;
  size_t connection_begin;
  size_t connection_count;
  size_t file_transfer_capacity;
  size_t pending_retry_cursor;
  size_t websocket_command_count;
  /* Admission includes unpublished copies and the owner's retained batch.
   * Counts are protected by server->mutex; pending payloads are owner-only. */
  size_t websocket_command_claims;
  size_t websocket_pending_count;
  atomic_int runtime_state;
  int terminal_status;
  bool network_initialized;
  /* External wake ingress, protected by server->mutex. Withdraw before stop;
   * network_initialized separately retains storage through cleanup failures. */
  bool wake_enabled;
  bool thread_started;
  bool file_runtime_initialized;
};

static inline cnet_client *chttp_server_owner_network(chttp_server_owner_lane *owner) {
  return owner != NULL ? owner->network : NULL;
}

static inline chttp_server_owner_runtime_state chttp_server_owner_runtime_state_get(
    const chttp_server_owner_lane *owner) {
  return owner != NULL
             ? (chttp_server_owner_runtime_state)atomic_load_explicit(
                   &owner->runtime_state, memory_order_acquire)
             : CHTTP_SERVER_OWNER_RUNTIME_DONE;
}

static inline bool chttp_server_owner_runtime_transition_valid(
    chttp_server_owner_runtime_state from,
    chttp_server_owner_runtime_state to) {
  return (from == CHTTP_SERVER_OWNER_RUNTIME_IDLE &&
          to == CHTTP_SERVER_OWNER_RUNTIME_STARTING) ||
         (from == CHTTP_SERVER_OWNER_RUNTIME_STARTING &&
          (to == CHTTP_SERVER_OWNER_RUNTIME_IDLE ||
           to == CHTTP_SERVER_OWNER_RUNTIME_READY)) ||
         (from == CHTTP_SERVER_OWNER_RUNTIME_READY &&
          to == CHTTP_SERVER_OWNER_RUNTIME_STOPPING) ||
         (from == CHTTP_SERVER_OWNER_RUNTIME_STOPPING &&
          to == CHTTP_SERVER_OWNER_RUNTIME_DONE);
}

static inline int chttp_server_owner_runtime_transition(
    chttp_server_owner_lane *owner,
    chttp_server_owner_runtime_state from,
    chttp_server_owner_runtime_state to) {
  int expected;
  if (owner == NULL || !chttp_server_owner_runtime_transition_valid(from, to))
    return SALTS_EINVAL;
  expected = (int)from;
  return atomic_compare_exchange_strong_explicit(
             &owner->runtime_state, &expected, (int)to,
             memory_order_acq_rel, memory_order_acquire)
             ? SALTS_OK
             : SALTS_EBUSY;
}

static inline cnet_client *chttp_server_connection_network(chttp_server_connection *connection) {
  return connection != NULL ? chttp_server_owner_network(connection->owner) : NULL;
}

static inline size_t chttp_server_owner_connection_end(
    const chttp_server_owner_lane *owner) {
  return owner != NULL ? owner->connection_begin + owner->connection_count : 0u;
}

size_t chttp_server_owner_lease_count(const chttp_server_owner_lane *owner);
size_t chttp_server_owner_admission_count(chttp_server_owner_lane *owner);
/* Owner-only bounded pass; next-pass cursor advances after each retry. */
int chttp_server_retry_pending(chttp_server_impl *server, chttp_server_owner_lane *owner);
void chttp_server_manager_retire(chttp_server_owner_lane *owner,
                                 chttp_server_connection *connection);
int chttp_server_manager_progress(chttp_server_owner_lane *owner);

typedef struct chttp_server_acceptor {
  cnet_listener listener;
  /* Prepared by the Configurator; used only by the listener thread. */
  cnet_owner_placement_hint *placement_hints;
  size_t admission_cursor;
  bool initialized;
} chttp_server_acceptor;

struct chttp_server_impl {
  chttp_server_deadlines deadlines;
  chttp_server_admission_fn admission;
  void *admission_user;
  chttp_server_admission_begin_fn admission_async;
  void *admission_async_user;
  chttp_server_config config;
  chttp_server_socket_options socket_options;
  chttp_server_execution_options execution_options;
  chttp_server_owner_placement_options owner_placement_options;
  bool websocket_dedicated_h1;
  char *host;
  char *session_cookie_name;
  chttp_server_route_record *routes;
  /* Optional immutable-after-start CRPC method registry owned by this host. */
  void *rpc_owner;
  char *route_paths;
  chttp_server_middleware *route_middleware;
  chttp_server_middleware *middleware;
  chttp_jwt_bearer_validator *jwt_bearer_validator;
  size_t route_count;
  size_t middleware_count;
  size_t max_response_wire_bytes;
  chttp_server_fallback_fn fallback;
  void *fallback_user;
  chttp_server_connection *connections;
  chttp_session_record *sessions;
  chttp_session_entry *session_entries;
  char *session_keys;
  char *session_values;
  sync_mutex_t session_mutex;
  cnet_client network;
  chttp_server_owner_lane owner;
  chttp_server_owner_lane *additional_owners;
  size_t owner_count;
  chttp_server_acceptor acceptor;
  cnet_tls_server tls_server;
  sync_mutex_t mutex;
  sync_cond_t changed;
  sync_thread_t thread;
  sync_thread_t listener_thread;
  chttp_server_stats stats;
  /* Owned numeric TLS failure evidence; protected by mutex like stats. Never
   * retain credential/provider pointers or infer verification from socket EOF. */
  uint64_t tls_failure_count;
  int tls_failure_status;
  crypto_tls_diagnostic tls_failure;
  chttp_server_websocket_profile *websocket_profile;
  size_t started_owner_count;
  size_t startup_reported_count;
  size_t ready_owner_count;
  size_t finished_owner_count;
  uint16_t startup_port;
  int startup_status;
  int listener_terminal_status;
  atomic_size_t buffer_bytes;
  atomic_size_t peak_buffer_bytes;
  _Atomic uint64_t rejected_buffer_allocations;
  bool startup_go;
  bool startup_abort;
  bool sync_initialized;
  bool session_sync_initialized;
  bool network_initialized;
  bool listener_thread_started;
  bool listener_startup_reported;
  bool listener_ready;
  bool listener_done;
  bool tls_initialized;
  bool thread_started;
  bool start_called;
  bool stop_requested;
  bool worker_done;
};

static inline chttp_server_owner_lane *chttp_server_owner_at(
    chttp_server_impl *server, size_t index) {
  if (server == NULL || index >= server->owner_count) return NULL;
  return index == 0u ? &server->owner : &server->additional_owners[index - 1u];
}

/* Configurator owns stopped construction and teardown after runtime drain. */
void chttp_server_impl_free(chttp_server_impl *server);
/* RPC registration records/borrowed descriptors outlive accepted callbacks. */
void chttp_server_rpc_owner_release(void *rpc_owner);
int chttp_server_connection_init(chttp_server_impl *server, chttp_server_connection *connection);
void chttp_server_connection_destroy(chttp_server_connection *connection);

/* Acceptor produces handoffs; Service Handlers on fixed Owners consume them.
 * The runtime owns thread/barrier coordination and calls cancel after listener_done. */
int chttp_server_acceptor_open(chttp_server_impl *server, uint16_t *out_port);
int chttp_server_acceptor_poll(chttp_server_impl *server, uint32_t timeout_ms);
int chttp_server_acceptor_close(chttp_server_impl *server);
int chttp_server_acceptor_destroy(chttp_server_impl *server);
int chttp_server_acceptor_cancel_pending(chttp_server_owner_lane *owner);
bool chttp_server_should_stop(chttp_server_impl *server);
/* Caller holds server->mutex through wake; network publication/destruction
 * uses that same lock. No callback or unbounded wait occurs in CNet wake. */
int chttp_server_owner_wake_locked(chttp_server_owner_lane *owner);
void chttp_server_stats_rejected_connection(chttp_server_impl *server);

int chttp_server_response_builder_init(chttp_server_response_builder *builder,
                                       const chttp_server_config *config);
int chttp_server_response_date(const chttp_server_response_builder *builder,
                               char output[CHTTP_SERVER_DATE_CAPACITY]);
int chttp_server_format_date(time_t value, char output[CHTTP_SERVER_DATE_CAPACITY]);
int chttp_server_send_file(chttp_server_response *response, unsigned int status_code,
    const char *content_type, const char *path, uint64_t offset, size_t length, bool bounded);
void chttp_server_response_builder_reset(chttp_server_response_builder *builder);
void chttp_server_response_builder_destroy(chttp_server_response_builder *builder);
void chttp_server_response_builder_close_source(chttp_server_response_builder *builder, int status);
void chttp_server_response_builder_release_retained_body(
    chttp_server_response_builder *builder);
int chttp_server_response_source_owned(chttp_server_response *response, unsigned int status_code,
                                       const char *content_type, const chttp_body_source *source,
                                       void (*cleanup)(void *user, int status), void *cleanup_user);
int chttp_server_response_serialize(const chttp_server_response_builder *builder,
                                    const chttp_server_request_view *request, unsigned char *output,
                                    size_t output_capacity, size_t *inout_size);
int chttp_server_response_serialize_headers(
    const chttp_server_response_builder *builder,
    const chttp_server_request_view *request,
    unsigned char *output, size_t output_capacity,
    size_t *inout_size);
int chttp_server_error_serialize(unsigned int status_code, unsigned char *output,
                                 size_t output_capacity, size_t *inout_size);

int chttp_server_request_state_init(chttp_server_request_state *state, chttp_server_impl *server);
void chttp_server_request_state_reset(chttp_server_request_state *state);
void chttp_server_request_terminal_notify(chttp_server_request_state *, int);
void chttp_server_request_state_destroy(chttp_server_request_state *state);
int chttp_server_request_admit(chttp_server_request_state *state,
                               const chttp_server_request_view *request, chttp_method route_method);
int chttp_server_dispatch_request(chttp_server_request_state *state,
                                  const chttp_server_request_view *request);
int chttp_server_request_body_open(chttp_server_request_state *state,
                                   const chttp_server_request_view *request,
                                   chttp_body_sink *out_sink);
int chttp_server_request_body_write(chttp_server_request_state *state, const void *data,
                                    size_t size);
void chttp_server_request_body_close(chttp_server_request_state *state, int status);
bool chttp_server_request_body_streaming(const chttp_server_request_state *state);

int chttp_server_route_register(chttp_server_impl *server,
                                const chttp_server_route_options *options);
int chttp_server_websocket_route_register(chttp_server_impl *server,
                                          const chttp_server_websocket_options *options);
void chttp_server_websocket_profile_reset(chttp_server_websocket_profile *profile);
int chttp_server_websocket_profile_callback_send_begin(
    chttp_websocket *websocket, chttp_server_websocket_profile *profile);
void chttp_server_websocket_profile_send_complete(
    chttp_server_connection *connection);
chttp_server_route_record *chttp_server_route_find(chttp_server_request_state *state,
                                                   chttp_method method, const char *path,
                                                   unsigned int *out_allowed_methods,
                                                   int *out_status);
int chttp_server_chain_run(chttp_server_chain *chain);

int chttp_server_websocket_upgrade(void *user, const chttp_server_request_view *request,
                                   chttp_server_parser_upgrade_action *out_action,
                                   unsigned int *out_http_status);
int chttp_server_websocket_input(chttp_server_connection *connection, const void *data,
                                 size_t size);
int chttp_server_websocket_send_complete(chttp_server_connection *connection);
int chttp_server_websocket_progress(chttp_server_connection *connection);
void chttp_server_websocket_transport_closed(chttp_server_connection *connection);
void chttp_server_websocket_reset(chttp_server_connection *connection);
int chttp_server_websocket_commands_progress(chttp_server_impl *server,
                                             chttp_server_owner_lane *owner);

int chttp_session_store_init(chttp_server_impl *server);
void chttp_session_store_destroy(chttp_server_impl *server);
int chttp_session_context_init(chttp_session_context *context,
                               chttp_server_impl *server);
void chttp_session_context_reset(chttp_session_context *context);
void chttp_session_context_destroy(chttp_session_context *context);
void chttp_session_request_begin(chttp_server_request_state *state,
                                 const chttp_server_request_view *request);
int chttp_session_request_finish(chttp_server_request_state *state);
int chttp_session_request_finish_deferred(chttp_server_request_state *, chttp_server_response *);
int chttp_session_work_attach(chttp_server_request_state *, chttp_session_work *);
void chttp_session_work_detach(chttp_server_request_state *, int);
void chttp_session_request_abort(chttp_server_request_state *state);

void chttp_server_stats_connection_open(chttp_server_impl *server);
void chttp_server_stats_connection_close(chttp_server_impl *server);
void chttp_server_stats_request(chttp_server_impl *server);
void chttp_server_stats_response(chttp_server_impl *server);
void chttp_server_stats_protocol_error(chttp_server_impl *server);
void chttp_server_stats_handler_error(chttp_server_impl *server);

int chttp_server_file_runtime_ensure(chttp_server_impl *server,
                                     chttp_server_owner_lane *owner,
                                     cflow_io_file_runtime **out_runtime);
int chttp_server_file_transfer_register(chttp_server_impl *server,
                                        chttp_server_owner_lane *owner,
                                        chttp_file_transfer *transfer);
int chttp_server_send_pending(chttp_server_connection *connection);
int chttp_server_buffer_grow(void *context, unsigned char **buffer, size_t *capacity,
                             size_t required, size_t limit, size_t preserve_size);
void chttp_server_buffer_release(void *context, unsigned char *buffer, size_t capacity);
int chttp_server_connection_reserve_outbound(chttp_server_connection *connection, size_t required);
void chttp_server_connection_release_outbound(chttp_server_connection *connection);
void chttp_server_connection_close(chttp_server_connection *connection);
void chttp_server_request_enrich(const chttp_server_connection *connection,
                                 chttp_server_request_view *request);

#endif /* CHTTP_SERVER_RUNTIME_H */
