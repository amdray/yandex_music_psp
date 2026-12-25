#ifndef YM_SERVICES_COVER_HTTP_CLIENT_H
#define YM_SERVICES_COVER_HTTP_CLIENT_H

#include "services/net_tls.h"

typedef struct {
    NetTlsConnection conn;
    int connected;
    char connected_host[96];
    int connected_port;
} CoverHttpClient;

void cover_http_client_init(CoverHttpClient *client);
void cover_http_client_shutdown(CoverHttpClient *client);

// Download HTTPS cover URL to file_path (keep-alive per CDN host).
// Returns 0 on success, -1 on error.
int cover_http_client_download(CoverHttpClient *client,
                               const char *url,
                               const char *file_path);

// Download HTTPS cover URL directly into RAM (zero Memory Stick writes).
// Returns 0 on success, -1 on error.
int cover_http_client_download_mem(CoverHttpClient *client,
                                   const char *url,
                                   unsigned char *out_buf,
                                   int max_bytes,
                                   int *out_size);

#endif
