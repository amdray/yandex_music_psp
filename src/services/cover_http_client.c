#include "services/cover_http_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <pspiofilemgr.h>
#include <pspkernel.h>
#include <pspthreadman.h>

#include "core/fs.h"
#include "core/logger.h"
#include "mbedtls/ssl.h"
#include "services/net_stack.h"

#define COVER_DEFAULT_PORT 443
#define HDR_BUF_SIZE (6 * 1024)
#define READ_BUF_SIZE 2048

typedef struct {
    SceUID fd;
    unsigned char *mem_buf;
    int mem_cap;
    int mem_len;
} CoverSink;

static int parse_https_url(const char *url, char *out_host, size_t host_cap,
                           int *out_port, const char **out_path)
{
    const char *p;
    const char *slash;
    const char *colon;
    size_t hlen;
    int port = COVER_DEFAULT_PORT;

    if (!url || !out_host || host_cap < 2 || !out_port || !out_path) return -1;
    if (strncmp(url, "https://", 8) != 0) return -1;
    p = url + 8;
    slash = strchr(p, '/');
    if (!slash || slash == p) return -1;

    colon = (const char *)memchr(p, ':', (size_t)(slash - p));
    if (colon) {
        hlen = (size_t)(colon - p);
        port = atoi(colon + 1);
        if (port <= 0 || port > 65535) return -1;
    } else {
        hlen = (size_t)(slash - p);
    }
    if (hlen == 0 || hlen >= host_cap) return -1;

    memcpy(out_host, p, hlen);
    out_host[hlen] = '\0';
    *out_port = port;
    *out_path = slash;
    return 0;
}

static int tls_write_all(NetTlsConnection *conn, const char *buf, size_t len)
{
    const unsigned char *p = (const unsigned char *)buf;
    size_t remaining = len;
    while (remaining > 0) {
        int rc = net_tls_write(conn, p, remaining);
        if (rc > 0) {
            p += rc;
            remaining -= (size_t)rc;
            continue;
        }
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
            sceKernelDelayThread(5 * 1000);
            continue;
        }
        return -1;
    }
    return 0;
}

static int sink_write_all(CoverSink *sink, const void *buf, int size)
{
    if (size <= 0) return 0;
    if (sink->mem_buf) {
        if (sink->mem_len + size > sink->mem_cap) {
            logLine("cover_http: mem buffer overflow (%d+%d > %d)\n",
                    sink->mem_len, size, sink->mem_cap);
            return -1;
        }
        memcpy(sink->mem_buf + sink->mem_len, buf, (size_t)size);
        sink->mem_len += size;
        return 0;
    }
    {
        const char *p = (const char *)buf;
        int remaining = size;
        while (remaining > 0) {
            int rc = fs_write(sink->fd, p, (SceSize)remaining);
            if (rc <= 0) {
                logLine("cover_http: file write error %d\n", rc);
                return -1;
            }
            p += rc;
            remaining -= rc;
        }
        return 0;
    }
}

static void client_disconnect(CoverHttpClient *client, const char *reason)
{
    if (client->connected) {
        logLine("cover_http: disconnect %s (%s)\n", client->connected_host, reason);
        net_tls_disconnect(&client->conn);
        client->connected = 0;
        client->connected_host[0] = '\0';
        client->connected_port = 0;
    }
}

static int client_connect(CoverHttpClient *client, const char *host, int port)
{
    logLine("cover_http: connect -> %s:%d\n", host, port);
    if (net_tls_connect(host, port, &client->conn) != 0) {
        logLine("cover_http: connect failed (%s)\n", host);
        return -1;
    }
    client->connected = 1;
    snprintf(client->connected_host, sizeof(client->connected_host), "%s", host);
    client->connected_port = port;
    return 0;
}

/* Returns: 0=ok, 1=redirect (redirect_out filled), -1=error */
static int do_download_once(CoverHttpClient *client, const char *host, const char *path,
                            const char *file_path,
                            unsigned char *mem_buf, int mem_cap, int *out_mem_size,
                            char *redirect_out, size_t redirect_cap)
{
    char request[512];
    char *hdr_buf;
    int hdr_len = 0;
    int hdr_done = 0;
    int status = 0;
    int content_length = -1;
    int conn_close = 0;
    int chunked = 0;
    const char *header_end_ptr;
    const char *body_ptr;
    int body_tail;
    CoverSink sink;
    int total_written = 0;
    int ret = -1;

    if (redirect_out && redirect_cap > 0) redirect_out[0] = '\0';
    if (out_mem_size) *out_mem_size = 0;

    snprintf(request, sizeof(request),
             "GET %s HTTP/1.1\r\n"
             "Host: %s\r\n"
             "User-Agent: PSP\r\n"
             "Accept: */*\r\n"
             "Connection: keep-alive\r\n"
             "\r\n",
             path, host);
    request[sizeof(request) - 1] = '\0';

    if (tls_write_all(&client->conn, request, strlen(request)) != 0) {
        logLine("cover_http: write failed\n");
        return -1;
    }

    hdr_buf = (char *)malloc((size_t)HDR_BUF_SIZE + 1);
    if (!hdr_buf) {
        logLine("cover_http: hdr_buf alloc failed\n");
        return -1;
    }

    while (!hdr_done && hdr_len < HDR_BUF_SIZE) {
        int space = HDR_BUF_SIZE - hdr_len;
        int rc = net_tls_read(&client->conn, (unsigned char *)hdr_buf + hdr_len, (size_t)space);
        if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
            break;
        }
        if (rc < 0) {
            if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
                sceKernelDelayThread(5 * 1000);
                continue;
            }
            logLine("cover_http: hdr read failed %d\n", rc);
            free(hdr_buf);
            return -1;
        }
        hdr_len += rc;
        hdr_buf[hdr_len] = '\0';
        if (strstr(hdr_buf, "\r\n\r\n")) {
            hdr_done = 1;
        }
    }

    if (!hdr_done) {
        logLine("cover_http: headers not complete (hdr_len=%d)\n", hdr_len);
        free(hdr_buf);
        return -1;
    }

    if (sscanf(hdr_buf, "HTTP/%*s %d", &status) != 1) {
        status = 0;
    }

    header_end_ptr = strstr(hdr_buf, "\r\n\r\n");
    {
        const char *p = hdr_buf;
        const char *end = header_end_ptr ? header_end_ptr : hdr_buf + hdr_len;
        const char *nl = strstr(p, "\r\n");
        if (nl) p = nl + 2;
        while (p < end) {
            const char *next = strstr(p, "\r\n");
            if (!next || next == p) break;
            size_t line_len = (size_t)(next - p);
            if (line_len >= 14 && strncasecmp(p, "Content-Length", 14) == 0) {
                const char *colon = (const char *)memchr(p, ':', line_len);
                if (colon) content_length = atoi(colon + 1);
            } else if (line_len >= 10 && strncasecmp(p, "Connection", 10) == 0) {
                const char *colon = (const char *)memchr(p, ':', line_len);
                if (colon) {
                    const char *val = colon + 1;
                    while (*val == ' ' || *val == '\t') val++;
                    if (strncasecmp(val, "close", 5) == 0) conn_close = 1;
                }
            } else if (line_len >= 17 && strncasecmp(p, "Transfer-Encoding", 17) == 0) {
                const char *colon = (const char *)memchr(p, ':', line_len);
                if (colon && strstr(colon, "chunked")) chunked = 1;
            } else if (line_len >= 8 && strncasecmp(p, "Location", 8) == 0 &&
                       redirect_out && redirect_cap > 0) {
                const char *colon = (const char *)memchr(p, ':', line_len);
                if (colon) {
                    const char *val = colon + 1;
                    size_t vlen;
                    while (val < next && (*val == ' ' || *val == '\t')) val++;
                    vlen = (size_t)(next - val);
                    if (vlen > 0 && vlen < redirect_cap) {
                        memcpy(redirect_out, val, vlen);
                        redirect_out[vlen] = '\0';
                    }
                }
            }
            p = next + 2;
        }
    }

    if ((status == 301 || status == 302 || status == 307 || status == 308) &&
        redirect_out && redirect_out[0]) {
        free(hdr_buf);
        client_disconnect(client, "redirect");
        return 1;
    }

    if (status < 200 || status >= 300) {
        logLine("cover_http: bad status %d (%s%s)\n", status, host, path);
        free(hdr_buf);
        if (conn_close || content_length != 0) {
            client_disconnect(client, "bad status");
        }
        return -1;
    }

    if (chunked) {
        logLine("cover_http: chunked response unsupported\n");
        free(hdr_buf);
        client_disconnect(client, "chunked");
        return -1;
    }
    if (content_length < 0 && !conn_close) {
        logLine("cover_http: no Content-Length, refusing\n");
        free(hdr_buf);
        client_disconnect(client, "no content-length");
        return -1;
    }
    if (mem_buf && content_length > mem_cap) {
        logLine("cover_http: body too large for mem (%d > %d)\n", content_length, mem_cap);
        free(hdr_buf);
        client_disconnect(client, "oversized");
        return -1;
    }

    body_ptr = header_end_ptr ? header_end_ptr + 4 : hdr_buf + hdr_len;
    body_tail = (int)(hdr_buf + hdr_len - body_ptr);
    if (body_tail < 0) body_tail = 0;
    if (content_length >= 0 && body_tail > content_length) body_tail = content_length;

    memset(&sink, 0, sizeof(sink));
    sink.fd = -1;
    if (mem_buf) {
        sink.mem_buf = mem_buf;
        sink.mem_cap = mem_cap;
    } else {
        fs_ensure_dir(file_path);
        sink.fd = fs_open(file_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
        if (sink.fd < 0) {
            logLine("cover_http: open failed '%s' 0x%08X\n", file_path, sink.fd);
            free(hdr_buf);
            return -1;
        }
    }

    if (body_tail > 0) {
        if (sink_write_all(&sink, body_ptr, body_tail) != 0) {
            goto done;
        }
        total_written += body_tail;
    }

    {
        char read_buf[READ_BUF_SIZE];
        while (content_length < 0 || total_written < content_length) {
            int want = READ_BUF_SIZE;
            if (content_length >= 0) {
                int remain = content_length - total_written;
                if (remain < want) want = remain;
            }
            int rc = net_tls_read(&client->conn, (unsigned char *)read_buf, (size_t)want);
            if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
                if (content_length < 0) {
                    conn_close = 1;
                    break;
                }
                logLine("cover_http: eof before body complete (%d/%d)\n",
                        total_written, content_length);
                goto done;
            }
            if (rc < 0) {
                if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
                    sceKernelDelayThread(5 * 1000);
                    continue;
                }
                logLine("cover_http: body read failed %d\n", rc);
                goto done;
            }
            if (sink_write_all(&sink, read_buf, rc) != 0) {
                goto done;
            }
            total_written += rc;
        }
    }

    if (total_written > 0) {
        ret = 0;
        if (out_mem_size) *out_mem_size = sink.mem_len;
    }

done:
    free(hdr_buf);
    if (ret == 0 && !net_tls_connection_is_current(&client->conn)) {
        ret = -1;
    }
    if (sink.fd >= 0) {
        fs_close(sink.fd);
        if (ret != 0 && file_path) {
            fs_remove(file_path);
        }
    }
    if (conn_close) {
        client_disconnect(client, "server Connection: close");
    }
    return ret;
}

static int download_dispatch(CoverHttpClient *client, const char *url,
                             const char *file_path,
                             unsigned char *mem_buf, int mem_cap, int *out_mem_size)
{
    char cur_url[256];
    char redirect_url[256];
    int hops;

    if (!client || !url || (!file_path && (!mem_buf || mem_cap <= 0))) return -1;
    snprintf(cur_url, sizeof(cur_url), "%s", url);

    for (hops = 0; hops < 3; hops++) {
        char host[96];
        int port = COVER_DEFAULT_PORT;
        const char *path = NULL;
        int rc;

        if (parse_https_url(cur_url, host, sizeof(host), &port, &path) != 0) {
            logLine("cover_http: invalid url '%s'\n", cur_url);
            return -1;
        }

        if (client->connected) {
            if (client->conn.network_generation != net_stack_get_generation()) {
                client_disconnect(client, "stale network generation");
            } else if (strcmp(client->connected_host, host) != 0 ||
                       client->connected_port != port) {
                client_disconnect(client, "host changed");
            }
        }

        if (!client->connected) {
            if (client_connect(client, host, port) != 0) return -1;
        }

        rc = do_download_once(client, host, path, file_path,
                              mem_buf, mem_cap, out_mem_size,
                              redirect_url, sizeof(redirect_url));
        if (rc < 0 && client->connected) {
            client_disconnect(client, "download error, retry");
            if (client_connect(client, host, port) != 0) return -1;
            rc = do_download_once(client, host, path, file_path,
                                  mem_buf, mem_cap, out_mem_size,
                                  redirect_url, sizeof(redirect_url));
            if (rc < 0) {
                client_disconnect(client, "retry failed");
            }
        }

        if (rc == 0) return 0;
        if (rc == 1 && redirect_url[0]) {
            snprintf(cur_url, sizeof(cur_url), "%s", redirect_url);
            continue;
        }
        return -1;
    }
    return -1;
}

void cover_http_client_init(CoverHttpClient *client)
{
    memset(client, 0, sizeof(CoverHttpClient));
    client->connected = 0;
}

void cover_http_client_shutdown(CoverHttpClient *client)
{
    client_disconnect(client, "shutdown");
}

int cover_http_client_download(CoverHttpClient *client,
                               const char *url,
                               const char *file_path)
{
    return download_dispatch(client, url, file_path, NULL, 0, NULL);
}

int cover_http_client_download_mem(CoverHttpClient *client,
                                   const char *url,
                                   unsigned char *out_buf,
                                   int max_bytes,
                                   int *out_size)
{
    return download_dispatch(client, url, NULL, out_buf, max_bytes, out_size);
}
