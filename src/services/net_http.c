#include "services/net_http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <strings.h>

#include <pspiofilemgr.h>
#include <pspkernel.h>
#include <pspthreadman.h>

#include "core/logger.h"
#include "core/fs.h"
#include "mbedtls/ssl.h"
#include <zlib.h>

// ------------------------------------------------------------------ helpers
static int parse_http_url(const char *url, int *out_is_https,
                          char *host, size_t host_len,
                          int *out_port, char *path, size_t path_len);
static int http_extract_location(const char *hdr, int hdr_len,
                                 const char *base_url,
                                 char *out_url, size_t out_size);
static int http_url_is_yandex(const char *url);
static int parse_http_response(const char *response, int response_size, int *out_status,
                                const char **out_body, int *out_body_size, int *out_chunked,
                                int *out_content_length, int *out_gzip);
static int parse_content_range(const char *response, int response_size,
                               int *out_start, int *out_end, int *out_total);
static int decode_chunked_body(const char *body, int body_size, char **out_body, int *out_size);
static int decode_gzip_body(const char *in, int in_size, char **out_body, int *out_size);
static char *read_tls_response(NetTlsConnection *conn, int initial_capacity, int *out_size);
static int http_request_length(const char *context, int requested, size_t *out_size);
static void http_log_large_alloc(const char *context, size_t size);
static int parse_chunk_size_hex(const char *line, int len, int *out_size);
static int stream_chunked_consume(const char *data, int size,
                                  NetHttpStreamChunkCallback on_chunk,
                                  void *user_data,
                                  int *state,
                                  int *chunk_remaining,
                                  char *line_buf,
                                  int *line_len,
                                  int *out_done);
static int write_fully(SceUID fd, const void *buf, int size);
static void http_jar_absorb(HttpCookieJar *jar, const char *hdr, int len);

#define HTTP_ALLOC_WARN_THRESHOLD (512 * 1024)
#define HTTP_CHUNK_LIMIT (256 * 1024)

#define HTTP_STREAM_STATE_CHUNK_SIZE_LINE 0
#define HTTP_STREAM_STATE_CHUNK_DATA 1
#define HTTP_STREAM_STATE_CHUNK_DATA_CR 2
#define HTTP_STREAM_STATE_CHUNK_DATA_LF 3
#define HTTP_STREAM_STATE_TRAILER_LINE 4

// Streaming header-accumulation buffer. HTTP response headers for these
// endpoints stay well under 2 KB in practice (calibrated 2026-04-03 against
// data/logs: max observed ~1.5 KB); 8 KB leaves wide margin.
#define HTTP_STREAM_HDR_BUF_SIZE (8 * 1024)
#define HTTP_MAX_REDIRECTS 4
#define HTTP_REDIRECT_URL_MAX 2048
#define HTTP_GZIP_DECODE_LIMIT (512 * 1024)

// ------------------------------------------------------- request/connection

// Build the HTTP request header block for `req` into `buf`.
// `accept` is the resolved Accept value; `send_client_header` adds the
// Yandex desktop-client identifier. Returns 0 on success, -1 if truncated.
static int http_build_request(char *buf, size_t bufsz, const HttpRequest *req,
                              int is_https, const char *host, int port, const char *path,
                              const char *accept, int payload_length,
                              int send_client_header)
{
    size_t off = 0;
    int n;

    const char *ua = req->user_agent ? req->user_agent : "PSP";

    if ((is_https && port == 443) || (!is_https && port == 80)) {
        n = snprintf(buf + off, bufsz - off,
                     "%s %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "User-Agent: %s\r\n",
                     req->method == HTTP_POST ? "POST" : "GET", path, host, ua);
    } else {
        n = snprintf(buf + off, bufsz - off,
                     "%s %s HTTP/1.1\r\n"
                     "Host: %s:%d\r\n"
                     "User-Agent: %s\r\n",
                     req->method == HTTP_POST ? "POST" : "GET", path, host, port, ua);
    }
    if (n < 0 || (size_t)n >= bufsz - off) return -1;
    off += (size_t)n;

    if (send_client_header) {
        const char *cli = (req->client_header && req->client_header[0])
            ? req->client_header : "YandexMusicDesktopAppWindows/5.95.0";
        n = snprintf(buf + off, bufsz - off,
                     "X-Yandex-Music-Client: %s\r\n", cli);
        if (n < 0 || (size_t)n >= bufsz - off) return -1;
        off += (size_t)n;
    }

    n = snprintf(buf + off, bufsz - off, "Accept: %s\r\n", accept);
    if (n < 0 || (size_t)n >= bufsz - off) return -1;
    off += (size_t)n;

    if (req->method == HTTP_POST) {
        n = snprintf(buf + off, bufsz - off,
                     "Content-Type: %s\r\n"
                     "Content-Length: %d\r\n",
                     req->content_type ? req->content_type : "application/json",
                     payload_length);
        if (n < 0 || (size_t)n >= bufsz - off) return -1;
        off += (size_t)n;
    }

    if (req->token) {
        n = snprintf(buf + off, bufsz - off, "Authorization: OAuth %s\r\n", req->token);
        if (n < 0 || (size_t)n >= bufsz - off) return -1;
        off += (size_t)n;
    }

    if (req->accept_gzip && !req->identity_encoding) {
        n = snprintf(buf + off, bufsz - off, "Accept-Encoding: gzip\r\n");
        if (n < 0 || (size_t)n >= bufsz - off) return -1;
        off += (size_t)n;
    } else if (req->identity_encoding) {
        n = snprintf(buf + off, bufsz - off, "Accept-Encoding: identity\r\n");
        if (n < 0 || (size_t)n >= bufsz - off) return -1;
        off += (size_t)n;
    }

    if (req->extra_headers && req->extra_headers[0]) {
        n = snprintf(buf + off, bufsz - off, "%s", req->extra_headers);
        if (n < 0 || (size_t)n >= bufsz - off) return -1;
        off += (size_t)n;
    }

    if (req->cookie_jar && req->cookie_jar->count > 0) {
        int cl;
        n = snprintf(buf + off, bufsz - off, "Cookie: ");
        if (n < 0 || (size_t)n >= bufsz - off) return -1;
        off += (size_t)n;
        cl = http_jar_format(req->cookie_jar, buf + off, (int)(bufsz - off));
        if (cl < 0) return -1;
        off += (size_t)cl;
        n = snprintf(buf + off, bufsz - off, "\r\n");
        if (n < 0 || (size_t)n >= bufsz - off) return -1;
        off += (size_t)n;
    }

    if (req->method == HTTP_GET && req->range_enabled) {
        n = snprintf(buf + off, bufsz - off, "Range: bytes=%d-\r\n",
                     req->range_start);
        if (n < 0 || (size_t)n >= bufsz - off) return -1;
        off += (size_t)n;
    }

    n = snprintf(buf + off, bufsz - off, "Connection: close\r\n\r\n");
    if (n < 0 || (size_t)n >= bufsz - off) return -1;

    return 0;
}

// Write exactly `len` bytes over TLS, yielding on WANT_READ/WANT_WRITE.
// Returns 0 on success, -1 on TLS error.
static int http_write_all(NetTlsConnection *conn, const void *data, size_t len)
{
    const unsigned char *p = (const unsigned char *)data;
    size_t remaining = len;
    while (remaining > 0) {
        int err = net_tls_write(conn, p, remaining);
        if (err > 0) {
            p += err;
            remaining -= (size_t)err;
            continue;
        }
        if (err == MBEDTLS_ERR_SSL_WANT_READ || err == MBEDTLS_ERR_SSL_WANT_WRITE) {
            /* Yield to other threads - prevents 100% CPU during network I/O */
            sceKernelDelayThread(1 * 1000);
            continue;
        }
        return -1;
    }
    return 0;
}

// Parse URL, open TLS, send request header (+ payload for POST).
// On success returns 0 with `conn` connected; on failure returns -1 with
// `conn` already disconnected (caller must not touch it).
static int map_tls_connect_error(int rc)
{
    switch (rc) {
    case NET_TLS_ERR_OFFLINE: return NET_HTTP_ERR_OFFLINE;
    case NET_TLS_ERR_DNS: return NET_HTTP_ERR_DNS;
    case NET_TLS_ERR_CONNECT: return NET_HTTP_ERR_CONNECT;
    case NET_TLS_ERR_CANCELLED: return NET_HTTP_STREAM_CANCELLED;
    default: return NET_HTTP_ERR_TLS;
    }
}

int net_http_error_is_network(int error_code)
{
    return error_code == NET_HTTP_ERR_OFFLINE ||
           error_code == NET_HTTP_ERR_DNS ||
           error_code == NET_HTTP_ERR_CONNECT ||
           error_code == NET_HTTP_ERR_TLS;
}

static int http_open(const HttpRequest *req, const char *accept,
                     int send_client_header, NetTlsConnection *conn)
{
    char host[128];
    char *path = NULL;
    char *request = NULL;
    size_t request_cap = 2048;
    int is_https = 1;
    int port = 443;
    int payload_length = 0;

    path = (char *)malloc(HTTP_REDIRECT_URL_MAX);
    if (!path) {
        logLine("http: path alloc failed\n");
        return -1;
    }

    if (parse_http_url(req->url, &is_https, host, sizeof(host), &port,
                       path, HTTP_REDIRECT_URL_MAX) != 0) {
        free(path);
        logLine("http: bad url\n");
        return -1;
    }

    if (req->method == HTTP_POST) {
        if (req->payload && req->payload_size >= 0) {
            payload_length = req->payload_size;
        } else if (req->payload) {
            payload_length = (int)strlen(req->payload);
        }
    }

    {
        int connect_rc = is_https
            ? net_tls_connect(host, port, conn)
            : net_tls_connect_plain(host, port, conn);
        if (connect_rc != 0) {
            int mapped = map_tls_connect_error(connect_rc);
            free(path);
            logLine("http: %s connect failed (%s:%d) rc=%d mapped=%d\n",
                    is_https ? "tls" : "tcp", host, port, connect_rc, mapped);
            return mapped;
        }
    }

    /* Request header buffer lives on the heap to keep worker stacks lean
     * (like_worker/cover_worker have tight 32-64 KB stacks under mbedTLS). */
    {
        size_t extra = 0;
        if (req->extra_headers) extra += strlen(req->extra_headers);
        if (req->cookie_jar && req->cookie_jar->count > 0)
            extra += (size_t)req->cookie_jar->count *
                     (HTTP_JAR_NAME + HTTP_JAR_VALUE + 4) + 16;
        request_cap = 4096 + extra;
        request = (char *)malloc(request_cap);
        if (!request) {
            logLine("http: request alloc failed %u\n", (unsigned)request_cap);
            free(path);
            net_tls_disconnect(conn);
            return -1;
        }
    }

    if (http_build_request(request, request_cap, req, is_https, host, port, path,
                           accept, payload_length, send_client_header) != 0) {
        logLine("http: request header too large\n");
        free(request);
        free(path);
        net_tls_disconnect(conn);
        return -1;
    }
    free(path);
    path = NULL;

    if (http_write_all(conn, request, strlen(request)) != 0) {
        logLine("http: write header failed\n");
        free(request);
        net_tls_disconnect(conn);
        return NET_HTTP_ERR_TLS;
    }
    free(request);
    request = NULL;

    if (req->method == HTTP_POST && req->payload && payload_length > 0) {
        if (http_write_all(conn, req->payload, (size_t)payload_length) != 0) {
            logLine("http: write payload failed\n");
            net_tls_disconnect(conn);
            return NET_HTTP_ERR_TLS;
        }
    }

    return 0;
}

// ------------------------------------------------------------ public: RAM

static int http_request_once(const HttpRequest *req, NetHttpResponse *out,
                             char *redirect_out, size_t redirect_cap)
{
    if (!req || !req->url || !out) {
        return -1;
    }

    memset(out, 0, sizeof(*out));
    if (redirect_out && redirect_cap > 0) redirect_out[0] = '\0';
    if (net_tls_cancel_requested()) return NET_HTTP_STREAM_CANCELLED;

    const char *accept = req->accept ? req->accept : "application/json";
    int initial_buffer = req->initial_buffer > 0 ? req->initial_buffer : HTTP_TLS_BUFFER_MEDIUM;

    NetTlsConnection conn;
    {
        int open_rc = http_open(req, accept, req->no_client_header ? 0 : 1, &conn);
        if (open_rc != 0) {
            return net_tls_cancel_requested() ? NET_HTTP_STREAM_CANCELLED : open_rc;
        }
    }

    int ret = NET_HTTP_ERR_PROTOCOL;
    char *response = NULL;
    int response_size = 0;

    response = read_tls_response(&conn, initial_buffer, &response_size);
    if (!response) {
        logLine("http: response read failed\n");
        ret = NET_HTTP_ERR_TLS;
        goto cleanup;
    }

    {
        const char *body_ptr = NULL;
        int body_len = 0;
        int chunked = 0;
        int content_length = -1;
        int is_gzip = 0;
        int status = 0;
        char *decoded = NULL;
        int decoded_size = 0;

        if (parse_http_response(response, response_size, &status, &body_ptr, &body_len,
                                &chunked, &content_length, &is_gzip) != 0) {
            logLine("http: parse failed\n");
            goto cleanup;
        }
        logLine("http: status=%d body_len=%d cl=%d chunked=%d gzip=%d\n",
                status, body_len, content_length, chunked, is_gzip);
        if (req->cookie_jar) {
            http_jar_absorb(req->cookie_jar, response,
                            (int)(body_ptr - response));
        }

        if (redirect_out && redirect_cap > 0 && req->method == HTTP_GET && !req->cookie_jar &&
            (status == 301 || status == 302 || status == 303 || status == 307 || status == 308)) {
            if (http_extract_location(response, (int)(body_ptr - response),
                                      req->url, redirect_out, redirect_cap) == 0) {
                out->status_code = status;
                ret = 0;
                goto cleanup;
            }
        }

        if (chunked) {
            if (decode_chunked_body(body_ptr, body_len, &decoded, &decoded_size) != 0) {
                logLine("http: chunked decode failed\n");
                goto cleanup;
            }
            out->body = decoded;
            out->body_size = decoded_size;
        } else {
            int copy_size = body_len;
            if (content_length >= 0 && content_length < copy_size) {
                copy_size = content_length;
            }
            size_t alloc_size = 0;
            if (http_request_length("http response body", copy_size, &alloc_size) != 0) {
                goto cleanup;
            }
            out->body = (char *)malloc(alloc_size + 1);
            if (!out->body) {
                logLine("http: malloc failed %zu\n", alloc_size);
                goto cleanup;
            }
            memcpy(out->body, body_ptr, alloc_size);
            out->body[alloc_size] = '\0';
            out->body_size = (int)alloc_size;
        }

        if (is_gzip && out->body && out->body_size > 0) {
            char *inflated = NULL;
            int inflated_size = 0;
            if (decode_gzip_body(out->body, out->body_size, &inflated, &inflated_size) != 0) {
                logLine("http: gzip decode failed in_size=%d\n", out->body_size);
                goto cleanup;
            }
            free(out->body);
            out->body = inflated;
            out->body_size = inflated_size;
        }

        out->status_code = status;
        out->is_chunked = chunked;
        ret = 0;
    }

cleanup:
    if (ret == 0 && !net_tls_connection_is_current(&conn)) {
        ret = NET_HTTP_ERR_OFFLINE;
    }
    if (response) {
        free(response);
    }
    net_tls_disconnect(&conn);
    if (net_tls_cancel_requested()) ret = NET_HTTP_STREAM_CANCELLED;
    if (ret != 0 && out->body) {
        free(out->body);
        memset(out, 0, sizeof(*out));
    }
    return ret;
}

int http_request(const HttpRequest *req, NetHttpResponse *out)
{
    HttpRequest cur_req;
    char *url_buf;
    char *next_url;
    int hop;
    int rc = NET_HTTP_ERR_PROTOCOL;

    if (!req || !req->url || !out) return -1;
    url_buf = (char *)malloc((size_t)HTTP_REDIRECT_URL_MAX * 2);
    if (!url_buf) return -1;
    next_url = url_buf + HTTP_REDIRECT_URL_MAX;

    cur_req = *req;
    for (hop = 0; hop <= HTTP_MAX_REDIRECTS; hop++) {
        next_url[0] = '\0';
        rc = http_request_once(&cur_req, out,
                               hop < HTTP_MAX_REDIRECTS ? next_url : NULL,
                               HTTP_REDIRECT_URL_MAX);
        if (rc != 0 || next_url[0] == '\0') {
            free(url_buf);
            return rc;
        }
        net_http_response_free(out);
        memcpy(url_buf, next_url, HTTP_REDIRECT_URL_MAX);
        url_buf[HTTP_REDIRECT_URL_MAX - 1] = '\0';
        cur_req.url = url_buf;
        if (!http_url_is_yandex(url_buf)) {
            cur_req.token = NULL;
            cur_req.no_client_header = 1;
            cur_req.client_header = NULL;
        }
        logLine("http: redirect #%d -> %s\n", hop + 1, url_buf);
    }
    free(url_buf);
    return NET_HTTP_ERR_PROTOCOL;
}

// -------------------------------------------------------- public: streaming

// Per-request body sink context passed through the chunked/content-length
// consumers. Funnels each body segment to file, callback and progress.
typedef struct {
    const HttpSink *sink;
    const NetTlsConnection *conn;
    SceUID fd;              // -1 if not writing to a file
    int total;             // body bytes emitted so far
    int content_length;    // -1 if unknown (chunked)
    int progress_base;     // absolute offset of this response body
    int progress_length;   // complete object length reported to callback
} StreamEmitCtx;

// Emit one body segment. Returns 0 to continue, NET_HTTP_STREAM_CANCELLED if a
// callback asked to cancel, -1 on write error or generic callback failure.
// Signature matches NetHttpStreamChunkCallback so it can drive the chunked
// consumer directly.
static int stream_emit(const char *data, int size, void *user)
{
    StreamEmitCtx *e = (StreamEmitCtx *)user;

    if (size <= 0) {
        return 0;
    }
    if (!net_tls_connection_is_current(e->conn)) {
        return NET_HTTP_ERR_OFFLINE;
    }
    if (e->fd >= 0) {
        if (write_fully(e->fd, data, size) != 0) {
            return -1;
        }
    }
    if (e->sink->on_chunk) {
        int rc = e->sink->on_chunk(data, size, e->sink->user);
        if (rc != 0) {
            return rc;   // propagate cancel/error code
        }
    }
    e->total += size;
    if (e->sink->on_progress) {
        int rc = e->sink->on_progress(e->progress_base + e->total,
                                      e->progress_length, e->sink->user);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

static int http_stream_once(const HttpRequest *req, const HttpSink *sink,
                            char *redirect_out, size_t redirect_cap)
{
    if (!req || !req->url || !sink) {
        return -1;
    }
    if (!sink->file_path && !sink->on_chunk && !sink->on_progress) {
        return -1;   // nowhere to put the body
    }
    if (redirect_out && redirect_cap > 0) redirect_out[0] = '\0';

    const char *accept = req->accept ? req->accept : "*/*";

    char *hdr_buf = (char *)malloc((size_t)HTTP_STREAM_HDR_BUF_SIZE + 1);
    if (!hdr_buf) {
        logLine("http: stream hdr alloc failed\n");
        return -1;
    }

    NetTlsConnection conn;
    {
        int open_rc = http_open(req, accept, /*send_client_header=*/0, &conn);
        if (open_rc != 0) {
            free(hdr_buf);
            return open_rc;
        }
    }

    int ret = NET_HTTP_ERR_PROTOCOL;
    SceUID fd = -1;
    int hdr_len = 0;
    int status = 0;
    int chunked = 0;
    int content_length = -1;
    int progress_base = 0;
    int progress_length = -1;
    const char *body_ptr = NULL;
    int body_len = 0;
    StreamEmitCtx emit = { 0 };

    // --- read response headers into hdr_buf (may carry initial body bytes) ---
    {
        int hdr_done = 0;
        while (!hdr_done && hdr_len < HTTP_STREAM_HDR_BUF_SIZE) {
            int space = HTTP_STREAM_HDR_BUF_SIZE - hdr_len;
            int err = net_tls_read(&conn, (unsigned char *)hdr_buf + hdr_len, (size_t)space);
            if (err == 0 || err == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
                break;
            }
            if (err < 0) {
                if (err == MBEDTLS_ERR_SSL_WANT_READ || err == MBEDTLS_ERR_SSL_WANT_WRITE) {
                    /* WANT_READ: psp_net_recv уже ждал в poll — не спим ещё раз. */
                    if (err == MBEDTLS_ERR_SSL_WANT_WRITE) sceKernelDelayThread(1 * 1000);
                    continue;
                }
                logLine("http: stream hdr read failed %d\n", err);
                ret = NET_HTTP_ERR_TLS;
                goto cleanup;
            }
            hdr_len += err;
            hdr_buf[hdr_len] = '\0';
            if (strstr(hdr_buf, "\r\n\r\n")) {
                hdr_done = 1;
            }
        }
        if (!hdr_done) {
            logLine("http: stream header not complete (hdr_len=%d)\n", hdr_len);
            goto cleanup;
        }
    }

    if (parse_http_response(hdr_buf, hdr_len, &status, &body_ptr, &body_len,
                            &chunked, &content_length, NULL) != 0) {
        logLine("http: stream header parse failed\n");
        goto cleanup;
    }
    logLine("http: stream status=%d chunked=%d cl=%d tail=%d\n",
            status, chunked, content_length, body_len);

    if (redirect_out && redirect_cap > 0 && req->method == HTTP_GET &&
        (status == 301 || status == 302 || status == 303 || status == 307 || status == 308)) {
        if (http_extract_location(hdr_buf, (int)(body_ptr - hdr_buf),
                                  req->url, redirect_out, redirect_cap) == 0) {
            ret = 0;
            goto cleanup;
        }
    }

    if (status < 200 || status >= 300) {
        logLine("http: stream bad status %d\n", status);
        goto cleanup;
    }

    if (req->range_enabled) {
        int range_start = -1;
        int range_end = -1;
        int range_total = -1;
        if (status == 200 && req->range_start == 0 &&
            (req->range_total == 0 || content_length == req->range_total)) {
            /* A server may legally ignore Range. Starting at zero remains
             * safe: the cache layer verifies the existing prefix bytewise. */
            progress_base = 0;
            progress_length = content_length;
        } else {
            if (status != 206 ||
                parse_content_range(hdr_buf, hdr_len, &range_start, &range_end,
                                    &range_total) != 0 ||
                range_start != req->range_start || range_end < range_start ||
                range_total <= range_end || range_end != range_total - 1 ||
                (req->range_total > 0 && range_total != req->range_total) ||
                (content_length >= 0 &&
                 content_length != range_end - range_start + 1)) {
                logLine("http: invalid range response status=%d requested=%d got=%d-%d/%d cl=%d\n",
                        status, req->range_start, range_start, range_end,
                        range_total, content_length);
                goto cleanup;
            }
            progress_base = range_start;
            progress_length = range_total;
        }
    } else {
        progress_length = content_length;
    }

    // --- file cache-hit: existing file already matches content length ---
    if (sink->file_path && content_length > 0) {
        SceIoStat st;
        memset(&st, 0, sizeof(st));
        if (fs_getstat(sink->file_path, &st) == 0 && (int)st.st_size == content_length) {
            logLine("http: stream cache hit '%s' size=%d\n", sink->file_path, content_length);
            if (!net_tls_connection_is_current(&conn)) goto cleanup;
            if (sink->on_progress &&
                sink->on_progress(content_length, content_length, sink->user) != 0) {
                goto cleanup;
            }
            ret = 0;
            goto cleanup;
        }
    }

    if (sink->file_path) {
        fs_ensure_dir(sink->file_path);
        fd = fs_open(sink->file_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
        if (fd < 0) {
            logLine("file: open failed '%s' 0x%08X\n", sink->file_path, fd);
            goto cleanup;
        }
    }

    emit = (StreamEmitCtx){ sink, &conn, fd, 0, content_length,
                            progress_base, progress_length };

    // Signal content_length to the consumer before the first body byte.
    if (sink->on_progress) {
        if (!net_tls_connection_is_current(&conn)) {
            ret = NET_HTTP_ERR_OFFLINE;
            goto cleanup;
        }
        int rc = sink->on_progress(progress_base, progress_length, sink->user);
        if (rc != 0) {
            if (rc == NET_HTTP_STREAM_CANCELLED) {
                ret = NET_HTTP_STREAM_CANCELLED;
            }
            goto cleanup;
        }
    }

    char *read_buf = (char *)malloc(8192);
    if (!read_buf) {
        logLine("http: stream read_buf alloc failed\n");
        goto cleanup;
    }

    if (chunked) {
        int st_state = HTTP_STREAM_STATE_CHUNK_SIZE_LINE;
        int chunk_remaining = 0;
        char chunk_line[64];
        int chunk_line_len = 0;
        int stream_done = 0;

        if (body_len > 0) {
            if (stream_chunked_consume(body_ptr, body_len, stream_emit, &emit,
                                       &st_state, &chunk_remaining,
                                       chunk_line, &chunk_line_len, &stream_done) != 0) {
                logLine("http: stream chunk decode failed (header tail)\n");
                free(read_buf);
                goto cleanup;
            }
        }

        while (!stream_done) {
            int err = net_tls_read(&conn, (unsigned char *)read_buf, 8192);
            if (err == 0 || err == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
                break;
            }
            if (err < 0) {
                if (err == MBEDTLS_ERR_SSL_WANT_READ || err == MBEDTLS_ERR_SSL_WANT_WRITE) {
                    /* WANT_READ: psp_net_recv уже ждал в poll — не спим ещё раз. */
                    if (err == MBEDTLS_ERR_SSL_WANT_WRITE) sceKernelDelayThread(1 * 1000);
                    continue;
                }
                logLine("http: stream body read failed %d\n", err);
                ret = NET_HTTP_ERR_TLS;
                free(read_buf);
                goto cleanup;
            }
            if (stream_chunked_consume(read_buf, err, stream_emit, &emit,
                                       &st_state, &chunk_remaining,
                                       chunk_line, &chunk_line_len, &stream_done) != 0) {
                logLine("http: stream chunk decode failed (len=%d)\n", err);
                free(read_buf);
                goto cleanup;
            }
        }

        if (!stream_done) {
            logLine("http: stream terminated before terminal chunk\n");
            free(read_buf);
            goto cleanup;
        }
        free(read_buf);
        ret = 0;
    } else {

        // Body bytes already present in the header buffer.
        if (body_len > 0) {
            int write_now = body_len;
            if (content_length >= 0 && write_now > content_length) {
                write_now = content_length;
            }
            int rc = stream_emit(body_ptr, write_now, &emit);
            if (rc != 0) {
                if (rc == NET_HTTP_STREAM_CANCELLED) {
                    ret = NET_HTTP_STREAM_CANCELLED;
                }
                free(read_buf);
                goto cleanup;
            }
        }

        while (content_length < 0 || emit.total < content_length) {
            int want = 8192;
            if (content_length >= 0) {
                int remain = content_length - emit.total;
                if (remain < want) {
                    want = remain;
                }
            }
            int err = net_tls_read(&conn, (unsigned char *)read_buf, (size_t)want);
            if (err == 0 || err == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
                break;
            }
            if (err < 0) {
                if (err == MBEDTLS_ERR_SSL_WANT_READ || err == MBEDTLS_ERR_SSL_WANT_WRITE) {
                    /* WANT_READ: psp_net_recv уже ждал в poll — не спим ещё раз. */
                    if (err == MBEDTLS_ERR_SSL_WANT_WRITE) sceKernelDelayThread(1 * 1000);
                    continue;
                }
                logLine("http: stream body read failed %d\n", err);
                ret = NET_HTTP_ERR_TLS;
                free(read_buf);
                goto cleanup;
            }
            int rc = stream_emit(read_buf, err, &emit);
            if (rc != 0) {
                if (rc == NET_HTTP_STREAM_CANCELLED) {
                    ret = NET_HTTP_STREAM_CANCELLED;
                }
                free(read_buf);
                goto cleanup;
            }
        }

        free(read_buf);
        if (content_length >= 0 && emit.total < content_length) {
            logLine("http: stream incomplete %d/%d\n", emit.total, content_length);
            ret = NET_HTTP_ERR_TLS;
        } else {
            ret = 0;
        }
    }

cleanup:
    if (ret == 0 && !net_tls_connection_is_current(&conn)) {
        ret = NET_HTTP_ERR_OFFLINE;
    }
    if (fd >= 0) {
        fs_close(fd);
        if (ret != 0 && sink->file_path) {
            logLine("file: removing incomplete '%s'\n", sink->file_path);
            fs_remove(sink->file_path);
        }
    }
    free(hdr_buf);
    net_tls_disconnect(&conn);
    return ret;
}

int http_stream(const HttpRequest *req, const HttpSink *sink)
{
    HttpRequest cur_req;
    char *url_buf;
    char *next_url;
    int hop;
    int rc = NET_HTTP_ERR_PROTOCOL;

    if (!req || !req->url || !sink) return -1;
    url_buf = (char *)malloc((size_t)HTTP_REDIRECT_URL_MAX * 2);
    if (!url_buf) return -1;
    next_url = url_buf + HTTP_REDIRECT_URL_MAX;

    cur_req = *req;
    for (hop = 0; hop <= HTTP_MAX_REDIRECTS; hop++) {
        next_url[0] = '\0';
        rc = http_stream_once(&cur_req, sink,
                              hop < HTTP_MAX_REDIRECTS ? next_url : NULL,
                              HTTP_REDIRECT_URL_MAX);
        if (rc != 0 || next_url[0] == '\0') {
            free(url_buf);
            return rc;
        }
        memcpy(url_buf, next_url, HTTP_REDIRECT_URL_MAX);
        url_buf[HTTP_REDIRECT_URL_MAX - 1] = '\0';
        cur_req.url = url_buf;
        if (!http_url_is_yandex(url_buf)) {
            cur_req.token = NULL;
            cur_req.no_client_header = 1;
            cur_req.client_header = NULL;
        }
        logLine("http: stream redirect #%d -> %s\n", hop + 1, url_buf);
    }
    free(url_buf);
    return NET_HTTP_ERR_PROTOCOL;
}

void net_http_response_free(NetHttpResponse *response)
{
    if (!response) {
        return;
    }
    if (response->body) {
        free(response->body);
        response->body = NULL;
    }
    response->body_size = 0;
    response->status_code = 0;
    response->is_chunked = 0;
}

// ============================================================== cookie jar

void http_jar_clear(HttpCookieJar *jar)
{
    if (jar) memset(jar, 0, sizeof(*jar));
}

const char *http_jar_get(const HttpCookieJar *jar, const char *name)
{
    int i;
    if (!jar || !name) return NULL;
    for (i = 0; i < jar->count; i++) {
        if (strcmp(jar->items[i].name, name) == 0) return jar->items[i].value;
    }
    return NULL;
}

int http_jar_format(const HttpCookieJar *jar, char *out, int out_sz)
{
    int i, off = 0;
    if (!jar || !out || out_sz <= 0) return -1;
    out[0] = '\0';
    for (i = 0; i < jar->count; i++) {
        int n = snprintf(out + off, (size_t)(out_sz - off), "%s%s=%s",
                         off ? "; " : "", jar->items[i].name,
                         jar->items[i].value);
        if (n < 0 || n >= out_sz - off) return -1;
        off += n;
    }
    return off;
}

static void http_jar_remove(HttpCookieJar *jar, int idx)
{
    if (idx < 0 || idx >= jar->count) return;
    if (idx != jar->count - 1) jar->items[idx] = jar->items[jar->count - 1];
    jar->count--;
}

// Одна строка "Set-Cookie: name=value; Attr...". line не NUL-терминирована.
static void http_jar_set_line(HttpCookieJar *jar, const char *v, const char *end)
{
    const char *eq, *semi;
    char name[HTTP_JAR_NAME];
    size_t nlen, vlen;
    int i, expired = 0;

    while (v < end && (*v == ' ' || *v == '\t')) v++;
    semi = memchr(v, ';', (size_t)(end - v));
    if (!semi) semi = end;
    eq = memchr(v, '=', (size_t)(semi - v));
    if (!eq || eq == v) return;
    nlen = (size_t)(eq - v);
    vlen = (size_t)(semi - eq - 1);
    if (nlen >= sizeof(name) || vlen >= HTTP_JAR_VALUE) {
        logLine("http: cookie too long (n=%u v=%u), skipped\n",
                (unsigned)nlen, (unsigned)vlen);
        return;
    }
    memcpy(name, v, nlen);
    name[nlen] = '\0';
    /* Удаление: пустое значение, Max-Age=0 или Expires в 1970. */
    if (vlen == 0) expired = 1;
    {
        const char *a = semi;
        while (a < end && !expired) {
            if ((size_t)(end - a) >= 9 && strncasecmp(a, "Max-Age=0", 9) == 0 &&
                (a + 9 == end || a[9] == ';' || a[9] == ' ')) expired = 1;
            if ((size_t)(end - a) >= 4 && strncmp(a, "1970", 4) == 0) expired = 1;
            a++;
        }
    }
    for (i = 0; i < jar->count; i++) {
        if (strcmp(jar->items[i].name, name) == 0) break;
    }
    if (expired) {
        if (i < jar->count) http_jar_remove(jar, i);
        return;
    }
    if (i == jar->count) {
        if (jar->count >= HTTP_JAR_MAX) {
            logLine("http: cookie jar full, '%s' skipped\n", name);
            return;
        }
        jar->count++;
        memcpy(jar->items[i].name, name, nlen + 1);
    }
    memcpy(jar->items[i].value, eq + 1, vlen);
    jar->items[i].value[vlen] = '\0';
}

// Разобрать все Set-Cookie из блока заголовков [hdr, hdr+len).
static void http_jar_absorb(HttpCookieJar *jar, const char *hdr, int len)
{
    const char *p = hdr, *end = hdr + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        const char *lt = le;
        if (lt > p && lt[-1] == '\r') lt--;
        if (lt - p > 11 && strncasecmp(p, "Set-Cookie:", 11) == 0) {
            http_jar_set_line(jar, p + 11, lt);
        }
        p = nl ? nl + 1 : end;
    }
}

// ============================================================ helper bodies

static int parse_http_url(const char *url, int *out_is_https,
                          char *host, size_t host_len,
                          int *out_port, char *path, size_t path_len)
{
    const char *p = url;
    const char *slash;
    const char *colon;
    const char *port_text;
    char *port_end;
    long parsed_port;
    size_t host_size;
    int is_https = 1;

    if (!url || !out_port) {
        return -1;
    }
    if (strncmp(p, "https://", 8) == 0) {
        is_https = 1;
        p += 8;
    } else if (strncmp(p, "http://", 7) == 0) {
        is_https = 0;
        p += 7;
    } else {
        return -1;
    }
    if (out_is_https) *out_is_https = is_https;

    slash = strchr(p, '/');
    if (!slash) {
        slash = p + strlen(p);
    }
    colon = memchr(p, ':', (size_t)(slash - p));
    host_size = colon ? (size_t)(colon - p) : (size_t)(slash - p);
    if (host_size == 0 || host_size + 1 > host_len) {
        return -1;
    }
    memcpy(host, p, host_size);
    host[host_size] = '\0';

    *out_port = is_https ? 443 : 80;
    if (colon) {
        port_text = colon + 1;
        if (port_text == slash) return -1;
        parsed_port = strtol(port_text, &port_end, 10);
        if (port_end != slash || parsed_port < 1 || parsed_port > 65535) {
            return -1;
        }
        *out_port = (int)parsed_port;
    }

    if (*slash == '\0') {
        if (path_len < 2) return -1;
        strcpy(path, "/");
    } else {
        if (strlen(slash) + 1 > path_len) {
            return -1;
        }
        strcpy(path, slash);
    }
    return 0;
}

static int http_url_is_yandex(const char *url)
{
    char host[128];
    char path[16];
    int port = 443;
    int is_https = 1;
    size_t hlen;
    if (!url) return 0;
    if (parse_http_url(url, &is_https, host, sizeof(host), &port, path, sizeof(path)) != 0) {
        /* Try with larger path scratch if path > 15 */
        const char *p = url;
        const char *s;
        const char *c;
        if (strncmp(p, "https://", 8) == 0) p += 8;
        else if (strncmp(p, "http://", 7) == 0) p += 7;
        else return 0;
        s = strchr(p, '/');
        if (!s) s = p + strlen(p);
        c = memchr(p, ':', (size_t)(s - p));
        hlen = c ? (size_t)(c - p) : (size_t)(s - p);
        if (hlen == 0 || hlen >= sizeof(host)) return 0;
        memcpy(host, p, hlen);
        host[hlen] = '\0';
    }
    hlen = strlen(host);
    if (hlen >= 11 && strcasecmp(host + hlen - 11, ".yandex.net") == 0) return 1;
    if (hlen >= 10 && strcasecmp(host + hlen - 10, ".yandex.ru") == 0) return 1;
    return 0;
}

static int http_extract_location(const char *hdr, int hdr_len,
                                 const char *base_url,
                                 char *out_url, size_t out_size)
{
    const char *p = hdr;
    const char *end = hdr + hdr_len;
    if (!hdr || hdr_len <= 0 || !out_url || out_size == 0) return -1;
    out_url[0] = '\0';

    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        const char *lt = le;
        if (lt > p && lt[-1] == '\r') lt--;
        if (lt - p > 9 && strncasecmp(p, "Location:", 9) == 0) {
            const char *v = p + 9;
            size_t vlen;
            while (v < lt && (*v == ' ' || *v == '\t')) v++;
            while (lt > v && (lt[-1] == ' ' || lt[-1] == '\t')) lt--;
            vlen = (size_t)(lt - v);
            if (vlen == 0) return -1;
            if ((vlen >= 8 && strncasecmp(v, "https://", 8) == 0) ||
                (vlen >= 7 && strncasecmp(v, "http://", 7) == 0)) {
                if (vlen + 1 > out_size) return -1;
                memcpy(out_url, v, vlen);
                out_url[vlen] = '\0';
                return 0;
            }
            if (vlen >= 2 && v[0] == '/' && v[1] == '/') {
                const char *scheme = (base_url && strncmp(base_url, "http://", 7) == 0)
                    ? "http:" : "https:";
                int n = snprintf(out_url, out_size, "%s%.*s", scheme, (int)vlen, v);
                return (n > 0 && (size_t)n < out_size) ? 0 : -1;
            }
            if (v[0] == '/' && base_url) {
                const char *bp = base_url;
                const char *scheme = "https://";
                const char *slash;
                int n;
                if (strncmp(bp, "https://", 8) == 0) { scheme = "https://"; bp += 8; }
                else if (strncmp(bp, "http://", 7) == 0) { scheme = "http://"; bp += 7; }
                else return -1;
                slash = strchr(bp, '/');
                if (!slash) slash = bp + strlen(bp);
                n = snprintf(out_url, out_size, "%s%.*s%.*s",
                             scheme, (int)(slash - bp), bp, (int)vlen, v);
                return (n > 0 && (size_t)n < out_size) ? 0 : -1;
            }
            return -1;
        }
        p = nl ? nl + 1 : end;
    }
    return -1;
}

static int parse_http_response(const char *response, int response_size, int *out_status,
                                const char **out_body, int *out_body_size, int *out_chunked,
                                int *out_content_length, int *out_gzip)
{
    const char *p;
    const char *end;
    const char *line_end = NULL;
    int status = 0;
    int chunked = 0;
    int content_length = -1;
    int is_gzip = 0;

    if (!response || response_size <= 0) {
        return -1;
    }
    p   = response;
    end = response + response_size;

    line_end = strstr(p, "\r\n");
    if (!line_end) {
        return -1;
    }
    if (sscanf(p, "HTTP/%*s %d", &status) != 1) {
        status = 0;
    }
    p = line_end + 2;

    while (p < end) {
        const char *next = strstr(p, "\r\n");
        size_t len;
        if (!next) {
            return -1;
        }
        if (next == p) {
            p = next + 2;
            break;
        }
        len = (size_t)(next - p);
        if (len > 0) {
            if (len >= 17 && strncasecmp(p, "Transfer-Encoding", 17) == 0) {
                const char *value = memchr(p, ':', len);
                if (value) {
                    value++;
                    while (value < next && (*value == ' ' || *value == '\t')) {
                        value++;
                    }
                    if (next - value >= 7 && strncasecmp(value, "chunked", 7) == 0) {
                        chunked = 1;
                    }
                }
            } else if (len >= 16 && strncasecmp(p, "Content-Encoding", 16) == 0) {
                const char *value = memchr(p, ':', len);
                if (value) {
                    value++;
                    while (value < next && (*value == ' ' || *value == '\t')) {
                        value++;
                    }
                    if ((next - value >= 4 && strncasecmp(value, "gzip", 4) == 0) ||
                        (next - value >= 6 && strncasecmp(value, "x-gzip", 6) == 0)) {
                        is_gzip = 1;
                    }
                }
            } else if (len >= 14 && strncasecmp(p, "Content-Length", 14) == 0) {
                const char *value = memchr(p, ':', len);
                if (value) {
                    content_length = atoi(value + 1);
                }
            }
        }
        p = next + 2;
    }

    if (p > end) {
        return -1;
    }

    if (out_status) {
        *out_status = status;
    }
    if (out_body) {
        *out_body = p;
    }
    if (out_body_size) {
        *out_body_size = (int)(end - p);
    }
    if (out_chunked) {
        *out_chunked = chunked;
    }
    if (out_content_length) {
        *out_content_length = content_length;
    }
    if (out_gzip) {
        *out_gzip = is_gzip;
    }
    return 0;
}

static int parse_content_range(const char *response, int response_size,
                               int *out_start, int *out_end, int *out_total)
{
    const char *p = response;
    const char *end = response + response_size;

    if (!response || response_size <= 0 || !out_start || !out_end || !out_total) {
        return -1;
    }

    while (p < end) {
        const char *next = strstr(p, "\r\n");
        size_t len;
        long long start;
        long long finish;
        long long total;

        if (!next) return -1;
        if (next == p) break;
        len = (size_t)(next - p);
        if (len >= 13 && strncasecmp(p, "Content-Range", 13) == 0) {
            const char *value = memchr(p, ':', len);
            if (!value) return -1;
            value++;
            while (value < next && (*value == ' ' || *value == '\t')) value++;
            if (sscanf(value, "bytes %lld-%lld/%lld", &start, &finish, &total) != 3 ||
                start < 0 || finish < 0 || total <= 0 ||
                start > 0x7fffffffLL || finish > 0x7fffffffLL ||
                total > 0x7fffffffLL) {
                return -1;
            }
            *out_start = (int)start;
            *out_end = (int)finish;
            *out_total = (int)total;
            return 0;
        }
        p = next + 2;
    }
    return -1;
}

static int decode_chunked_body(const char *body, int body_size, char **out_body, int *out_size)
{
    const char *p;
    const char *end;
    int capacity = body_size > 0 ? body_size : 256;
    int size = 0;
    char *out = (char *)malloc((size_t)capacity + 1);

    if (!body || body_size <= 0) {
        free(out);
        return -1;
    }
    if (!out) {
        return -1;
    }
    p   = body;
    end = body + body_size;
    http_log_large_alloc("chunk decoder (initial)", (size_t)capacity);

    while (p < end) {
        const char *line_end = strstr(p, "\r\n");
        int chunk_size = 0;
        int have_digit = 0;
        int after_size = 0;
        if (!line_end) {
            logLine("http: chunked no CRLF at p+%d (body_size=%d)\n", (int)(p - body), body_size);
            free(out);
            return -1;
        }
        for (const char *c = p; c < line_end; c++) {
            if (*c == ';') {
                break;
            }
            if (isxdigit((unsigned char)*c)) {
                int digit = 0;
                if (after_size) {
                    logLine("http: invalid chunk size char after whitespace 0x%02X\n", (unsigned char)*c);
                    free(out);
                    return -1;
                }
                if (*c >= '0' && *c <= '9') {
                    digit = *c - '0';
                } else if (*c >= 'a' && *c <= 'f') {
                    digit = 10 + (*c - 'a');
                } else if (*c >= 'A' && *c <= 'F') {
                    digit = 10 + (*c - 'A');
                }
                if (chunk_size > (HTTP_CHUNK_LIMIT - digit) / 16) {
                    logLine("http: suspicious chunk size overflow (limit=%d)\n", HTTP_CHUNK_LIMIT);
                    free(out);
                    return -1;
                }
                chunk_size = chunk_size * 16 + digit;
                have_digit = 1;
            } else if (*c == ' ' || *c == '\t') {
                if (have_digit) {
                    after_size = 1;
                }
            } else {
                logLine("http: invalid chunk size char 0x%02X\n", (unsigned char)*c);
                free(out);
                return -1;
            }
        }
        if (!have_digit || chunk_size > HTTP_CHUNK_LIMIT) {
            logLine("http: suspicious chunk size %d (limit=%d)\n", chunk_size, HTTP_CHUNK_LIMIT);
            free(out);
            return -1;
        }
        p = line_end + 2;
        if (chunk_size == 0) {
            break;
        }
        if (p + chunk_size + 2 > end) {
            logLine("http: chunked overflow chunk=%d remaining=%d decoded=%d\n", chunk_size, (int)(end - p), size);
            free(out);
            return -1;
        }
        if (size + chunk_size > capacity) {
            int new_capacity = capacity * 2;
            if (new_capacity < size + chunk_size) {
                new_capacity = size + chunk_size;
            }
            if (new_capacity < 0) {
                logLine("http: chunk capacity overflow\n");
                free(out);
                return -1;
            }
            http_log_large_alloc("chunk decoder (resize)", (size_t)new_capacity);
            char *next = (char *)realloc(out, (size_t)new_capacity + 1);
            if (!next) {
                free(out);
                return -1;
            }
            out = next;
            capacity = new_capacity;
        }
        memcpy(out + size, p, (size_t)chunk_size);
        size += chunk_size;
        p += chunk_size;
        if (p + 2 > end || p[0] != '\r' || p[1] != '\n') {
            free(out);
            return -1;
        }
        p += 2;
    }

    out[size] = '\0';
    if (out_body) {
        *out_body = out;
    } else {
        free(out);
    }
    if (out_size) {
        *out_size = size;
    }
    return 0;
}

static int decode_gzip_body(const char *in, int in_size, char **out_body, int *out_size)
{
    z_stream strm;
    int cap;
    char *out;
    int zrc;

    if (!in || in_size <= 0 || !out_body || !out_size) return -1;
    memset(&strm, 0, sizeof(strm));
    if (inflateInit2(&strm, 16 + MAX_WBITS) != Z_OK) {
        return -1;
    }

    cap = in_size * 4;
    if (cap < 4096) cap = 4096;
    if (cap > HTTP_GZIP_DECODE_LIMIT) cap = HTTP_GZIP_DECODE_LIMIT;
    out = (char *)malloc((size_t)cap + 1);
    if (!out) {
        inflateEnd(&strm);
        return -1;
    }

    strm.next_in = (Bytef *)in;
    strm.avail_in = (uInt)in_size;

    for (;;) {
        if ((int)strm.total_out >= cap) {
            int ncap = cap * 2;
            char *next;
            if (ncap > HTTP_GZIP_DECODE_LIMIT) ncap = HTTP_GZIP_DECODE_LIMIT;
            if (ncap <= cap) {
                free(out);
                inflateEnd(&strm);
                return -1;
            }
            next = (char *)realloc(out, (size_t)ncap + 1);
            if (!next) {
                free(out);
                inflateEnd(&strm);
                return -1;
            }
            out = next;
            cap = ncap;
        }
        strm.next_out = (Bytef *)(out + strm.total_out);
        strm.avail_out = (uInt)(cap - (int)strm.total_out);
        zrc = inflate(&strm, Z_NO_FLUSH);
        if (zrc == Z_STREAM_END) {
            break;
        }
        if (zrc != Z_OK) {
            free(out);
            inflateEnd(&strm);
            return -1;
        }
        if (strm.avail_in == 0 && strm.avail_out > 0) {
            free(out);
            inflateEnd(&strm);
            return -1;
        }
    }

    out[strm.total_out] = '\0';
    *out_body = out;
    *out_size = (int)strm.total_out;
    inflateEnd(&strm);
    return 0;
}

static char *read_tls_response(NetTlsConnection *conn, int initial_capacity, int *out_size)
{
    char *buffer = NULL;
    int capacity = initial_capacity;
    int size = 0;
    int headers_done = 0;
    int header_size = 0;
    int content_length = -1;
    int is_chunked = 0;

    if (capacity <= 0) {
        logLine("tls: invalid initial capacity %d\n", capacity);
        return NULL;
    }

    buffer = (char *)malloc((size_t)capacity + 1);
    if (!buffer) {
        logLine("tls: malloc failed %d\n", capacity);
        return NULL;
    }
    http_log_large_alloc("tls buffer (initial)", (size_t)capacity);

    while (1) {
        /* Stop reading if we have received all body bytes per Content-Length. */
        if (headers_done && !is_chunked && content_length >= 0) {
            int body_received = size - header_size;
            if (body_received >= content_length) {
                break;
            }
        }

        /* Binary-safe terminal chunk check (works for both JSON and gzip!). */
        if (headers_done && is_chunked) {
            int body_received = size - header_size;
            if ((body_received >= 7 &&
                 memcmp(buffer + size - 7, "\r\n0\r\n\r\n", 7) == 0) ||
                (body_received == 5 &&
                 memcmp(buffer + header_size, "0\r\n\r\n", 5) == 0)) {
                break;
            }
        }

        int read = net_tls_read(conn, (unsigned char *)buffer + size, capacity - size);
        if (read == 0 || read == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
            break;
        }
        if (read < 0) {
            if (read == MBEDTLS_ERR_SSL_WANT_READ || read == MBEDTLS_ERR_SSL_WANT_WRITE) {
                continue;
            }
            logLine("tls: read FAILED %d\n", read);
            free(buffer);
            return NULL;
        }
        size += read;
        buffer[size] = '\0';

        /* After headers arrive, parse content-length/chunked once (bounded to headers). */
        if (!headers_done) {
            const char *hdr_end = strstr(buffer, "\r\n\r\n");
            if (hdr_end) {
                headers_done = 1;
                header_size = (int)(hdr_end + 4 - buffer);
                const char *cl = strstr(buffer, "Content-Length:");
                if (!cl || cl > hdr_end) cl = strstr(buffer, "content-length:");
                if (cl && cl < hdr_end) {
                    content_length = atoi(cl + 15);
                }
                const char *te = strstr(buffer, "Transfer-Encoding:");
                if (!te || te > hdr_end) te = strstr(buffer, "transfer-encoding:");
                if (te && te < hdr_end) {
                    const char *te_end = strstr(te, "\r\n");
                    const char *ck = strstr(te, "chunked");
                    if (ck && te_end && ck < te_end) {
                        is_chunked = 1;
                    }
                }
            }
        }

        if (size >= capacity) {
            int new_capacity = capacity * 2;
            char *next = (char *)realloc(buffer, (size_t)new_capacity + 1);
            if (!next) {
                logLine("tls: realloc failed %d\n", new_capacity);
                free(buffer);
                return NULL;
            }
            http_log_large_alloc("tls buffer (resize)", (size_t)new_capacity);
            buffer = next;
            capacity = new_capacity;
        }
    }

    buffer[size] = '\0';
    if (out_size) {
        *out_size = size;
    }
    return buffer;
}

static int parse_chunk_size_hex(const char *line, int len, int *out_size)
{
    int value = 0;
    int saw_digit = 0;
    int i;

    if (!line || len <= 0 || !out_size) {
        return -1;
    }

    for (i = 0; i < len; ++i) {
        char c = line[i];
        int digit = 0;

        if (c == ';') {
            break;
        }
        if (c == ' ' || c == '\t') {
            if (saw_digit) {
                break;
            }
            continue;
        }

        if (c >= '0' && c <= '9') {
            digit = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            digit = 10 + (c - 'a');
        } else if (c >= 'A' && c <= 'F') {
            digit = 10 + (c - 'A');
        } else {
            return -1;
        }

        saw_digit = 1;
        if (value > (HTTP_CHUNK_LIMIT / 16)) {
            return -1;
        }
        value = value * 16 + digit;
        if (value > HTTP_CHUNK_LIMIT) {
            return -1;
        }
    }

    if (!saw_digit) {
        return -1;
    }

    *out_size = value;
    return 0;
}

static int stream_chunked_consume(const char *data, int size,
                                  NetHttpStreamChunkCallback on_chunk,
                                  void *user_data,
                                  int *state,
                                  int *chunk_remaining,
                                  char *line_buf,
                                  int *line_len,
                                  int *out_done)
{
    int i = 0;

    if (!data || size < 0 || !on_chunk || !state || !chunk_remaining || !line_buf || !line_len || !out_done) {
        return -1;
    }

    while (i < size) {
        if (*state == HTTP_STREAM_STATE_CHUNK_SIZE_LINE) {
            char c = data[i++];
            if (*line_len >= 62) {
                return -1;
            }
            line_buf[*line_len] = c;
            (*line_len)++;

            if (c == '\n') {
                int parse_len = *line_len;
                int chunk_size = 0;

                if (parse_len >= 2 && line_buf[parse_len - 2] == '\r') {
                    parse_len -= 2;
                } else if (parse_len >= 1) {
                    parse_len -= 1;
                }

                if (parse_chunk_size_hex(line_buf, parse_len, &chunk_size) != 0) {
                    return -1;
                }

                *line_len = 0;
                if (chunk_size == 0) {
                    *state = HTTP_STREAM_STATE_TRAILER_LINE;
                } else {
                    *chunk_remaining = chunk_size;
                    *state = HTTP_STREAM_STATE_CHUNK_DATA;
                }
            }
            continue;
        }

        if (*state == HTTP_STREAM_STATE_CHUNK_DATA) {
            int left = size - i;
            int consume = left;
            if (consume > *chunk_remaining) {
                consume = *chunk_remaining;
            }

            if (consume <= 0) {
                return -1;
            }

            if (on_chunk(data + i, consume, user_data) != 0) {
                return -1;
            }

            i += consume;
            *chunk_remaining -= consume;

            if (*chunk_remaining == 0) {
                *state = HTTP_STREAM_STATE_CHUNK_DATA_CR;
            }
            continue;
        }

        if (*state == HTTP_STREAM_STATE_CHUNK_DATA_CR) {
            if (data[i++] != '\r') {
                return -1;
            }
            *state = HTTP_STREAM_STATE_CHUNK_DATA_LF;
            continue;
        }

        if (*state == HTTP_STREAM_STATE_CHUNK_DATA_LF) {
            if (data[i++] != '\n') {
                return -1;
            }
            *state = HTTP_STREAM_STATE_CHUNK_SIZE_LINE;
            continue;
        }

        if (*state == HTTP_STREAM_STATE_TRAILER_LINE) {
            char c = data[i++];
            if (*line_len >= 62) {
                return -1;
            }
            line_buf[*line_len] = c;
            (*line_len)++;

            if (c == '\n') {
                if (*line_len == 2 && line_buf[0] == '\r' && line_buf[1] == '\n') {
                    *out_done = 1;
                    return 0;
                }
                *line_len = 0;
            }
            continue;
        }

        return -1;
    }

    return 0;
}

// Write exactly `size` bytes to fd in a retry loop.
// sceIoWrite() may return less than requested on some PSP firmware builds;
// this helper ensures the full chunk is committed before returning.
// Returns 0 on success, -1 if a write error or zero-progress write occurs.
static int write_fully(SceUID fd, const void *buf, int size)
{
    const char *p = (const char *)buf;
    int remaining = size;
    while (remaining > 0) {
        int rc = fs_write(fd, p, (SceSize)remaining);
        if (rc < 0) {
            logLine("file: write error 0x%08X\n", rc);
            return -1;
        }
        if (rc == 0) {
            logLine("file: write returned 0, disk full?\n");
            return -1;
        }
        p += rc;
        remaining -= rc;
    }
    return 0;
}

static int http_request_length(const char *context, int requested, size_t *out_size)
{
    if (requested < 0) {
        logLine("http: bad %s length %d\n", context, requested);
        return -1;
    }
    size_t size = (size_t)requested;
    if (size >= HTTP_ALLOC_WARN_THRESHOLD) {
        logLine("http: %s allocation %zu bytes\n", context, size);
    }
    if (out_size) {
        *out_size = size;
    }
    return 0;
}

static void http_log_large_alloc(const char *context, size_t size)
{
    if (size >= HTTP_ALLOC_WARN_THRESHOLD) {
        logLine("http: %s allocation %zu bytes\n", context, size);
    }
}
