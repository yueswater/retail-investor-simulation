/* _POSIX_C_SOURCE / _DEFAULT_SOURCE: needed for getaddrinfo-free raw socket
 * use, strdup, and friends under -std=c17 (strict ISO C17 does not declare
 * any of the POSIX socket API). */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "http_server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

/* Hard safety caps: this is a research tool handling small JSON payloads
 * (order submissions, account summaries), never large uploads. Anything
 * beyond these sizes is rejected rather than grown without bound. */
#define HTTP_MAX_HEADER_BYTES (64 * 1024)
#define HTTP_MAX_BODY_BYTES (4 * 1024 * 1024)
#define HTTP_RECV_CHUNK 4096
#define HTTP_ACCEPT_POLL_MS 200

/* Default bound on how long serve_connection() may block in recv()/send()
 * on any one accepted connection, overridable via HTTP_CONN_TIMEOUT_SEC
 * (tests use a short override). Without this, a client that connects and
 * then sends nothing (or stops mid-body) blocks this single-threaded
 * server's accept loop indefinitely -- every OTHER agent sharing this
 * bank_server would be stuck behind it. */
#define HTTP_DEFAULT_CONN_TIMEOUT_SEC 30

struct http_server {
    int listen_fd;
    int port;
    atomic_int stop_requested;
    int conn_timeout_sec;
};

void http_response_set_json(http_response_t *resp, int status_code, const char *json_text) {
    resp->status_code = status_code;
    free(resp->body);
    resp->body = json_text ? strdup(json_text) : strdup("");
    strncpy(resp->content_type, "application/json", sizeof(resp->content_type) - 1);
    resp->content_type[sizeof(resp->content_type) - 1] = '\0';
}

http_server_t *http_server_create(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return NULL;

    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = inet_addr("127.0.0.1"); /* loopback only, see header comment */
    addr.sin_port = htons((uint16_t)port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return NULL;
    }
    if (listen(fd, 16) != 0) {
        close(fd);
        return NULL;
    }

    int actual_port = port;
    if (port == 0) {
        struct sockaddr_in bound;
        socklen_t len = sizeof(bound);
        if (getsockname(fd, (struct sockaddr *)&bound, &len) == 0) {
            actual_port = ntohs(bound.sin_port);
        }
    }

    http_server_t *server = (http_server_t *)malloc(sizeof(http_server_t));
    if (!server) {
        close(fd);
        return NULL;
    }
    int conn_timeout_sec = HTTP_DEFAULT_CONN_TIMEOUT_SEC;
    const char *timeout_env = getenv("HTTP_CONN_TIMEOUT_SEC");
    if (timeout_env && timeout_env[0] != '\0') {
        int parsed = atoi(timeout_env);
        if (parsed > 0) conn_timeout_sec = parsed;
    }

    server->listen_fd = fd;
    server->port = actual_port;
    server->conn_timeout_sec = conn_timeout_sec;
    atomic_init(&server->stop_requested, 0);
    return server;
}

int http_server_port(const http_server_t *server) {
    return server ? server->port : -1;
}

void http_server_stop(http_server_t *server) {
    if (!server) return;
    atomic_store(&server->stop_requested, 1);
}

void http_server_destroy(http_server_t *server) {
    if (!server) return;
    if (server->listen_fd >= 0) close(server->listen_fd);
    free(server);
}

/* ---- request parsing helpers --------------------------------------------- */

/* Reads from fd into *buf (realloc'd as needed) until `needle` is found
 * within the accumulated bytes, or the hard cap is hit, or the peer closes
 * the connection. Returns the byte offset right after the end of `needle`
 * on success (and *len is the total bytes currently buffered), or -1 on
 * error/cap-exceeded/EOF-before-match. */
static long recv_until(int fd, char **buf, size_t *cap, size_t *len, const char *needle,
                        size_t max_total) {
    size_t needle_len = strlen(needle);
    for (;;) {
        if (*len >= needle_len) {
            /* Search only the tail that could newly contain the needle,
             * but for simplicity (payloads are small) just search the
             * whole buffer each time. */
            for (size_t i = 0; i + needle_len <= *len; i++) {
                if (memcmp(*buf + i, needle, needle_len) == 0) {
                    return (long)(i + needle_len);
                }
            }
        }
        if (*len >= max_total) return -1;

        if (*len + HTTP_RECV_CHUNK + 1 > *cap) {
            size_t new_cap = (*cap == 0) ? (HTTP_RECV_CHUNK * 2) : (*cap * 2);
            char *grown = (char *)realloc(*buf, new_cap);
            if (!grown) return -1;
            *buf = grown;
            *cap = new_cap;
        }
        ssize_t n = recv(fd, *buf + *len, HTTP_RECV_CHUNK, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1; /* peer closed before we found the needle */
        *len += (size_t)n;
        (*buf)[*len] = '\0';
    }
}

static int recv_exact(int fd, char *buf, size_t want_already_have, size_t want_total) {
    size_t have = want_already_have;
    while (have < want_total) {
        ssize_t n = recv(fd, buf + have, want_total - have, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        have += (size_t)n;
    }
    return 0;
}

static void header_find_value(const char *headers_block, const char *name, char *out, size_t out_size) {
    out[0] = '\0';
    size_t name_len = strlen(name);
    const char *p = headers_block;
    while (*p != '\0') {
        const char *line_end = strstr(p, "\r\n");
        size_t line_len = line_end ? (size_t)(line_end - p) : strlen(p);
        if (line_len > name_len && strncasecmp(p, name, name_len) == 0 && p[name_len] == ':') {
            const char *v = p + name_len + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t vlen = (size_t)((p + line_len) - v);
            if (vlen >= out_size) vlen = out_size - 1;
            memcpy(out, v, vlen);
            out[vlen] = '\0';
            return;
        }
        if (!line_end) break;
        p = line_end + 2;
    }
}

/* Parses "METHOD PATH HTTP/x.y" into method/path (query string, if any, is
 * stripped from path). Returns 0 on success, -1 on malformed request line. */
static int parse_request_line(const char *line, char *method, size_t method_size, char *path,
                                size_t path_size) {
    const char *sp1 = strchr(line, ' ');
    if (!sp1) return -1;
    size_t mlen = (size_t)(sp1 - line);
    if (mlen == 0 || mlen >= method_size) return -1;
    memcpy(method, line, mlen);
    method[mlen] = '\0';

    const char *path_start = sp1 + 1;
    const char *sp2 = strchr(path_start, ' ');
    if (!sp2) return -1;
    size_t plen = (size_t)(sp2 - path_start);
    if (plen == 0 || plen >= path_size) return -1;
    memcpy(path, path_start, plen);
    path[plen] = '\0';

    char *q = strchr(path, '?');
    if (q) *q = '\0';
    return 0;
}

static void send_response(int fd, const http_response_t *resp) {
    const char *body = resp->body ? resp->body : "";
    size_t body_len = strlen(body);
    const char *status_text;
    switch (resp->status_code) {
        case 200: status_text = "OK"; break;
        case 201: status_text = "Created"; break;
        case 400: status_text = "Bad Request"; break;
        case 401: status_text = "Unauthorized"; break;
        case 403: status_text = "Forbidden"; break;
        case 404: status_text = "Not Found"; break;
        case 409: status_text = "Conflict"; break;
        default: status_text = (resp->status_code >= 500) ? "Internal Server Error" : "Error"; break;
    }
    const char *content_type = resp->content_type[0] ? resp->content_type : "application/json";

    char header[512];
    int header_len = snprintf(header, sizeof(header),
                               "HTTP/1.1 %d %s\r\n"
                               "Content-Type: %s\r\n"
                               "Content-Length: %zu\r\n"
                               "Connection: close\r\n"
                               "\r\n",
                               resp->status_code, status_text, content_type, body_len);
    if (header_len > 0) {
        ssize_t sent_h = 0;
        size_t to_send_h = (size_t)header_len;
        while ((size_t)sent_h < to_send_h) {
            ssize_t n = send(fd, header + sent_h, to_send_h - (size_t)sent_h, 0);
            if (n <= 0) return;
            sent_h += n;
        }
    }
    size_t sent_b = 0;
    while (sent_b < body_len) {
        ssize_t n = send(fd, body + sent_b, body_len - sent_b, 0);
        if (n <= 0) return;
        sent_b += (size_t)n;
    }
}

/* Services exactly one connection end-to-end: parse request, call handler,
 * write response, done. Never keeps the connection open afterwards. */
static void serve_connection(int conn_fd, http_handler_fn_t handler, void *user_data) {
    char *buf = NULL;
    size_t cap = 0, len = 0;

    long header_end = recv_until(conn_fd, &buf, &cap, &len, "\r\n\r\n", HTTP_MAX_HEADER_BYTES);
    if (header_end < 0) {
        free(buf);
        return;
    }

    char line1[2048];
    const char *first_crlf = strstr(buf, "\r\n");
    size_t line1_len = first_crlf ? (size_t)(first_crlf - buf) : 0;
    if (line1_len == 0 || line1_len >= sizeof(line1)) {
        free(buf);
        return;
    }
    memcpy(line1, buf, line1_len);
    line1[line1_len] = '\0';

    http_request_t req;
    memset(&req, 0, sizeof(req));
    if (parse_request_line(line1, req.method, sizeof(req.method), req.path, sizeof(req.path)) != 0) {
        free(buf);
        return;
    }

    /* headers_block spans from just after the request line to just before
     * the terminating blank line. */
    const char *headers_block = first_crlf + 2;
    header_find_value(headers_block, "Authorization", req.authorization, sizeof(req.authorization));

    char content_length_str[32];
    header_find_value(headers_block, "Content-Length", content_length_str, sizeof(content_length_str));
    size_t content_length = content_length_str[0] ? (size_t)strtoul(content_length_str, NULL, 10) : 0;
    if (content_length > HTTP_MAX_BODY_BYTES) {
        free(buf);
        return;
    }

    size_t have_body_already = len - (size_t)header_end;
    size_t total_needed = (size_t)header_end + content_length;
    if (total_needed + 1 > cap) {
        char *grown = (char *)realloc(buf, total_needed + 1);
        if (!grown) {
            free(buf);
            return;
        }
        buf = grown;
        cap = total_needed + 1;
    }
    if (have_body_already < content_length) {
        if (recv_exact(conn_fd, buf, len, total_needed) != 0) {
            free(buf);
            return;
        }
        len = total_needed;
        buf[len] = '\0';
    }

    req.body_len = content_length;
    req.body = (char *)malloc(content_length + 1);
    if (!req.body) {
        free(buf);
        return;
    }
    if (content_length > 0) {
        memcpy(req.body, buf + header_end, content_length);
    }
    req.body[content_length] = '\0';
    free(buf);

    http_response_t resp;
    memset(&resp, 0, sizeof(resp));
    resp.status_code = 500;
    handler(&req, &resp, user_data);
    if (resp.body == NULL) {
        http_response_set_json(&resp, resp.status_code, "{\"error\":\"empty handler response\"}");
    }
    send_response(conn_fd, &resp);

    free(resp.body);
    free(req.body);
}

int http_server_run(http_server_t *server, http_handler_fn_t handler, void *user_data) {
    if (!server || !handler) return -1;

    while (!atomic_load(&server->stop_requested)) {
        fd_set readset;
        FD_ZERO(&readset);
        FD_SET(server->listen_fd, &readset);
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = HTTP_ACCEPT_POLL_MS * 1000;

        int rc = select(server->listen_fd + 1, &readset, NULL, NULL, &tv);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (rc == 0) continue; /* timed out, loop back to check stop_requested */

        int conn_fd = accept(server->listen_fd, NULL, NULL);
        if (conn_fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == ECONNABORTED) continue;
            continue;
        }

        /* Bound every blocking recv()/send() on this connection so a
         * client that connects and goes silent (or trickles a body in
         * forever) cannot freeze the whole single-threaded accept loop. */
        struct timeval conn_tv;
        conn_tv.tv_sec = server->conn_timeout_sec;
        conn_tv.tv_usec = 0;
        setsockopt(conn_fd, SOL_SOCKET, SO_RCVTIMEO, &conn_tv, sizeof(conn_tv));
        setsockopt(conn_fd, SOL_SOCKET, SO_SNDTIMEO, &conn_tv, sizeof(conn_tv));

        serve_connection(conn_fd, handler, user_data);
        close(conn_fd);
    }
    return 0;
}
