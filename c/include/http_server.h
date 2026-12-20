/*
 * http_server.h
 *
 * A deliberately minimal, single-threaded, blocking HTTP/1.1 server built
 * directly on POSIX sockets (socket/bind/listen/accept) -- no third-party
 * HTTP framework, per the project's "no unnecessary frameworks" rule and
 * because this machine cannot install new -dev packages anyway.
 *
 * Scope, by design (see src/http_server.c for the full rationale):
 *   - One request per connection. No keep-alive, no chunked
 *     transfer-encoding, no pipelining. Every response includes
 *     "Connection: close" and the socket is closed right after.
 *   - Only Content-Length-delimited bodies are supported (sufficient for
 *     this project's small JSON request bodies).
 *   - Loopback-only (127.0.0.1): this is a research tool that runs the bank
 *     service and the backtest orchestrator as two local processes on one
 *     machine, not a service exposed to any network. Plaintext HTTP (no
 *     TLS) is an explicit, documented simplification for that reason --
 *     session tokens still gate every account-mutating operation (see
 *     bank_api.h), they are just not encrypted in transit, which is an
 *     acceptable tradeoff for a localhost-only research harness and would
 *     NOT be acceptable for anything internet-facing.
 *   - This module knows nothing about banking/trading -- it is a generic,
 *     reusable request/response plumbing layer. src/bank_api.c supplies
 *     the actual handler function.
 */
#ifndef AI_TRADING_HTTP_SERVER_H
#define AI_TRADING_HTTP_SERVER_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HTTP_METHOD_MAXLEN 8
#define HTTP_PATH_MAXLEN 256
#define HTTP_AUTH_HEADER_MAXLEN 512

typedef struct {
    char method[HTTP_METHOD_MAXLEN];        /* "GET" / "POST" / etc, NUL-terminated */
    char path[HTTP_PATH_MAXLEN];             /* request path, query string stripped off */
    char authorization[HTTP_AUTH_HEADER_MAXLEN]; /* raw Authorization header value, "" if absent */
    char *body;                               /* heap, NUL-terminated; "" (never NULL) if empty */
    size_t body_len;                           /* length of body, excluding the NUL */
} http_request_t;

typedef struct {
    int status_code;    /* e.g. 200, 400, 401, 403, 404, 409, 500 */
    char *body;          /* heap, owned by the handler until it hands the response back;
                           * http_server_run() frees it after writing the response. */
    char content_type[64];
} http_response_t;

/* Convenience: sets resp->status_code, duplicates json_text into resp->body
 * (heap, so the caller's own buffer may be freed immediately after), and
 * sets content_type to "application/json". */
void http_response_set_json(http_response_t *resp, int status_code, const char *json_text);

typedef void (*http_handler_fn_t)(const http_request_t *req, http_response_t *resp, void *user_data);

typedef struct http_server http_server_t;

/* Creates a listening socket bound to 127.0.0.1:port with a small backlog.
 * Returns NULL on failure (bind/listen error, invalid port, etc). */
http_server_t *http_server_create(int port);

/* Runs the accept loop: blocks until a client connects (bounded by a short
 * select() timeout so http_server_stop() from another thread is noticed
 * promptly), reads exactly one HTTP request off the connection, invokes
 * `handler` exactly once, writes the response, and closes the connection.
 * Repeats until http_server_stop() has been called. Returns 0 on a clean
 * stop, -1 if the listening socket itself failed irrecoverably. */
int http_server_run(http_server_t *server, http_handler_fn_t handler, void *user_data);

/* Thread-safe. Asks a concurrently-running http_server_run() (on another
 * thread) to return soon. Idempotent. */
void http_server_stop(http_server_t *server);

/* Returns the TCP port this server is actually bound to (useful when
 * http_server_create() was called with port 0, i.e. "pick any free port",
 * which the test suite uses to avoid port collisions between test runs). */
int http_server_port(const http_server_t *server);

/* Closes the listening socket and frees the server. Must only be called
 * after http_server_run() has returned. */
void http_server_destroy(http_server_t *server);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_HTTP_SERVER_H */
