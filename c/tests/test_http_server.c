/* _POSIX_C_SOURCE: pthreads + strdup need POSIX declarations under
 * strict -std=c17. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

/*
 * test_http_server.c
 *
 * Exercises the generic HTTP/1.1 server plumbing in http_server.h in
 * isolation, with no bank/trading logic involved: starts a server on an
 * ephemeral port in a background thread, hits it with real libcurl
 * requests (this test links bankhttp, which already depends on
 * CURL::libcurl for backtest_runner's HTTP client, so no new dependency is
 * introduced), and checks that method/path/headers/body round-trip
 * correctly and that http_server_stop() actually stops the accept loop.
 */
#include <arpa/inet.h>
#include <assert.h>
#include <curl/curl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "http_server.h"

struct curl_buf {
    char *data;
    size_t len;
};

static size_t write_cb(void *contents, size_t size, size_t nmemb, void *userp) {
    size_t realsize = size * nmemb;
    struct curl_buf *buf = (struct curl_buf *)userp;
    char *ptr = (char *)realloc(buf->data, buf->len + realsize + 1);
    if (!ptr) return 0;
    buf->data = ptr;
    memcpy(&buf->data[buf->len], contents, realsize);
    buf->len += realsize;
    buf->data[buf->len] = '\0';
    return realsize;
}

static long do_request(const char *method, const char *url, const char *auth_header,
                        const char *post_body, char **out_body) {
    CURL *curl = curl_easy_init();
    assert(curl != NULL);
    struct curl_buf buf = {NULL, 0};
    struct curl_slist *headers = NULL;
    if (auth_header) headers = curl_slist_append(headers, auth_header);

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&buf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (strcmp(method, "POST") == 0) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_body ? post_body : "");
    }

    long status = 0;
    CURLcode rc = curl_easy_perform(curl);
    if (rc == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    *out_body = buf.data;
    return (rc == CURLE_OK) ? status : -1;
}

/* Echoes back method/path/authorization/body as JSON-ish text so the test
 * can assert on exactly what the server parsed. */
static void echo_handler(const http_request_t *req, http_response_t *resp, void *user_data) {
    (void)user_data;
    if (strcmp(req->path, "/notfound") == 0) {
        http_response_set_json(resp, 404, "{\"error\":\"not found\"}");
        return;
    }
    char out[4096];
    snprintf(out, sizeof(out), "{\"method\":\"%s\",\"path\":\"%s\",\"auth\":\"%s\",\"body\":\"%s\"}",
              req->method, req->path, req->authorization, req->body ? req->body : "");
    http_response_set_json(resp, 200, out);
}

typedef struct {
    http_server_t *server;
} server_thread_arg_t;

static void *server_thread_main(void *arg) {
    server_thread_arg_t *a = (server_thread_arg_t *)arg;
    http_server_run(a->server, echo_handler, NULL);
    return NULL;
}

int main(void) {
    /* Short override so the slowloris test below doesn't need to wait out
     * the real 30s production default. Must be set BEFORE
     * http_server_create(), which reads it once at creation time. */
    setenv("HTTP_CONN_TIMEOUT_SEC", "1", 1);

    curl_global_init(CURL_GLOBAL_DEFAULT);

    http_server_t *server = http_server_create(0 /* ephemeral port */);
    assert(server != NULL);
    int port = http_server_port(server);
    assert(port > 0);

    pthread_t thread;
    server_thread_arg_t arg = {server};
    assert(pthread_create(&thread, NULL, server_thread_main, &arg) == 0);

    char url[256];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/some/path", port);

    /* --- GET with an Authorization header round-trips correctly --- */
    char *body = NULL;
    long status = do_request("GET", url, "Authorization: Bearer abc123", NULL, &body);
    assert(status == 200);
    assert(body != NULL);
    assert(strstr(body, "\"method\":\"GET\"") != NULL);
    assert(strstr(body, "\"path\":\"/some/path\"") != NULL);
    assert(strstr(body, "\"auth\":\"Bearer abc123\"") != NULL);
    free(body);
    body = NULL;

    /* --- POST with a JSON body round-trips correctly --- */
    status = do_request("POST", url, NULL, "{\"hello\":\"world\"}", &body);
    assert(status == 200);
    assert(strstr(body, "\"method\":\"POST\"") != NULL);
    assert(strstr(body, "hello") != NULL);
    free(body);
    body = NULL;

    /* --- query strings are stripped from path --- */
    char url_q[300];
    snprintf(url_q, sizeof(url_q), "http://127.0.0.1:%d/some/path?x=1&y=2", port);
    status = do_request("GET", url_q, NULL, NULL, &body);
    assert(status == 200);
    assert(strstr(body, "\"path\":\"/some/path\"") != NULL);
    free(body);
    body = NULL;

    /* --- handler-controlled 404 --- */
    char url_404[300];
    snprintf(url_404, sizeof(url_404), "http://127.0.0.1:%d/notfound", port);
    status = do_request("GET", url_404, NULL, NULL, &body);
    assert(status == 404);
    free(body);
    body = NULL;

    /* --- a client that connects but sends nothing must not block the
     * single-threaded accept loop forever (slowloris-style). With
     * HTTP_CONN_TIMEOUT_SEC=1 (set at the top of main()), the server's
     * recv() on this stuck connection times out and the connection is
     * dropped; a SECOND, well-behaved client must then still be served
     * promptly. Before the fix, this second request would hang until
     * curl's own 5s CURLOPT_TIMEOUT fired and failed it. --- */
    {
        int stuck_fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(stuck_fd >= 0);
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t)port);
        addr.sin_addr.s_addr = inet_addr("127.0.0.1");
        int conn_rc = connect(stuck_fd, (struct sockaddr *)&addr, sizeof(addr));
        assert(conn_rc == 0);
        /* Deliberately send nothing and leave the connection open. */

        char *body2 = NULL;
        long status2 = do_request("GET", url, NULL, NULL, &body2);
        assert(status2 == 200);
        free(body2);

        close(stuck_fd);
    }

    /* --- stop the server and make sure the thread exits --- */
    http_server_stop(server);
    pthread_join(thread, NULL);

    http_server_destroy(server);
    curl_global_cleanup();

    printf("test_http_server: ALL TESTS PASSED\n");
    return 0;
}
