#include <sys/select.h>
#include <curl/curl.h>
#include "services/ym_api.h"

#include <string.h>
#include <stdio.h>
#include <time.h>
#include <mbedtls/base64.h>
#include <mbedtls/md.h>
#include <cjson/cJSON.h>
#include "core/json.h"

#include "core/logger.h"
#include "services/net_http.h"

#define YM_FILE_INFO_V2_SECRET "p93jhgh689SBReK6ghtw62"
#define YM_FILE_INFO_SECRET "kzqU4XhfCaY6B6JTHODeq5"
#define YM_ANDROID_CLIENT_HDR "YandexMusicAndroid/24026621"
#define YM_FILE_INFO_CODECS_MP3 "mp3"
/* FLAC family: native FLAC and FLAC in MP4. */
#define YM_FILE_INFO_CODECS_FLAC \
    "flac,flac-mp4"
#define YM_FILE_INFO_CODECS_FLAC_NC \
    "flacflac-mp4"
#define YM_FILE_INFO_CODECS_AAC "aac-mp4"
#define YM_FILE_INFO_TRANSPORTS "raw"
#define YM_FILE_INFO_TRANSPORTS_ENC "encraw"

static int ym_download_build_file_info_url(const char *endpoint_path,
                                             const char *secret,
                                             const char *track_id,
                                             const char *quality,
                                             const char *codecs_query,
                                             const char *codecs_sign,
                                             const char *transports,
                                             char *out_url, size_t out_size)
{
    const mbedtls_md_info_t *md_info;
    time_t now;
    char ts[24];
    char sign_input[128];
    unsigned char digest[32];
    unsigned char sign_b64_raw[64];
    char sign_b64[64];
    char *sign_query;
    size_t olen = 0;
    int url_len;

    if (!endpoint_path || !secret || !track_id || !quality || !codecs_query ||
        !codecs_sign || !transports || !out_url || out_size == 0) {
        return -1;
    }

    now = time(NULL);
    if (now <= 0) {
        logLine("ym_api_download: cannot read system time\n");
        return -1;
    }
    snprintf(ts, sizeof(ts), "%ld", (long)now);
    ts[sizeof(ts) - 1] = '\0';

    /* Подпись — по списку кодеков БЕЗ запятых (проверено живым API). */
    snprintf(sign_input, sizeof(sign_input), "%s%s%s%s%s",
             ts, track_id, quality,
             codecs_sign, transports);
    sign_input[sizeof(sign_input) - 1] = '\0';

    md_info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md_info ||
        mbedtls_md_hmac(md_info,
                        (const unsigned char *)secret,
                        strlen(secret),
                        (const unsigned char *)sign_input,
                        strlen(sign_input),
                        digest) != 0) {
        logLine("ym_api_download: HMAC-SHA256 failed\n");
        return -1;
    }

    if (mbedtls_base64_encode(sign_b64_raw, sizeof(sign_b64_raw), &olen,
                              digest, sizeof(digest)) != 0 ||
        olen >= sizeof(sign_b64)) {
        logLine("ym_api_download: base64 failed\n");
        return -1;
    }
    memcpy(sign_b64, sign_b64_raw, olen);
    sign_b64[olen] = '\0';
    while (olen > 0 && sign_b64[olen - 1] == '=') {
        sign_b64[--olen] = '\0';
    }

    sign_query = curl_easy_escape(NULL, sign_b64, 0);
    if (!sign_query) {
        logLine("ym_api_download: sign urlencode failed\n");
        return -1;
    }

    url_len = snprintf(out_url, out_size,
                       "https://api.music.yandex.net/%s"
                       "?ts=%s&trackId=%s&quality=%s&codecs=%s&sign=%s&transports=%s",
                       endpoint_path, ts, track_id, quality, codecs_query,
                       sign_query, transports);
    curl_free(sign_query);
    if (url_len < 0 || (size_t)url_len >= out_size) {
        logLine("ym_api_download: URL truncated need=%d have=%u\n",
                url_len, (unsigned int)out_size);
        out_url[0] = '\0';
        return -1;
    }
    return 0;
}

static int ym_json_string_nonempty(cJSON *node)
{
    return node && cJSON_IsString(node) && node->valuestring && node->valuestring[0] != '\0';
}

/* Сервер отдаёт кодек-семейство в плоской форме: flac-mp4 (контейнер MP4),
 * aac-mp4 и т.д. want — семейство ("flac"/"aac"/"mp3"). */
static int ym_codec_family_match(const char *want, const char *got)
{
    if (!want || !got || !got[0]) return 0;
    if (strcmp(want, "mp3") == 0) return strcmp(got, "mp3") == 0;
    if (strcmp(want, "flac") == 0) {
        return strcmp(got, "flac") == 0 || strcmp(got, "flac-mp4") == 0;
    }
    if (strcmp(want, "aac") == 0) {
        return strcmp(got, "aac") == 0 || strcmp(got, "aac-mp4") == 0;
    }
    return strcmp(want, got) == 0;
}

static YmStatus ym_download_fetch_variant(YmApiContext *ctx,
                                            const char *endpoint_path,
                                            const char *secret,
                                            const char *client_hdr,
                                            const char *track_id,
                                            const char *quality,
                                            const char *codecs_query,
                                            const char *codecs_sign,
                                            const char *transports,
                                            const char *want_codec,
                                            YmDownloadVariant *out)
{
    NetHttpResponse response;
    char url[512];
    cJSON *root = NULL;
    cJSON *result = NULL;
    cJSON *download_info = NULL;
    cJSON *codec = NULL;
    cJSON *transport = NULL;
    cJSON *bitrate = NULL;
    cJSON *key = NULL;
    cJSON *url_node = NULL;
    const char *direct_url = NULL;
    int bitrate_kbps = 0;
    int want_enc = 0;
    int ret;

    if (!ctx || !ctx->oauth_token || !endpoint_path || !secret ||
        !track_id || !quality || !codecs_query ||
        !codecs_sign || !transports || !want_codec || !out ||
        track_id[0] == '\0') {
        logLine("ym_api_download: invalid args ctx=%d token=%d track_id=%d out=%d\n",
                ctx ? 1 : 0,
                (ctx && ctx->oauth_token) ? 1 : 0,
                track_id ? 1 : 0,
                out ? 1 : 0);
        logger_flush();
        return YM_ERR_PARSE;
    }
    memset(out, 0, sizeof(*out));

    if (ym_download_build_file_info_url(endpoint_path, secret, track_id, quality,
                                          codecs_query, codecs_sign, transports,
                                          url, sizeof(url)) != 0) {
        logger_flush();
        return YM_ERR_PARSE;
    }

    logLine("ym_api_download: fetch %s/%s via %s track_id='%s'\n",
            want_codec, transports, endpoint_path, track_id);

    memset(&response, 0, sizeof(response));
    ret = http_request(&(HttpRequest){
        .method = HTTP_GET, .url = url, .token = ctx->oauth_token,
        .client_header = client_hdr,
        .initial_buffer = HTTP_TLS_BUFFER_SMALL
    }, &response);
    if (ret != 0) {
        logLine("ym_api_download: HTTP GET failed rc=%d\n", ret);
        logger_flush();
        net_http_response_free(&response);
        if (ret == NET_HTTP_STREAM_CANCELLED) return YM_ERR_CANCELLED;
        return net_http_error_is_network(ret) ? YM_ERR_NETWORK : YM_ERR_HTTP;
    }

    if (response.status_code == 401 || response.status_code == 403) {
        logLine("ym_api_download: auth failed status=%d\n", response.status_code);
        logger_flush();
        net_http_response_free(&response);
        return YM_ERR_AUTH;
    }

    if (response.status_code != 200 || !response.body || response.body_size <= 0) {
        logLine("ym_api_download: bad response status=%d body=%d size=%d\n",
                response.status_code,
                response.body ? 1 : 0,
                response.body_size);
        logger_flush();
        net_http_response_free(&response);
        return YM_ERR_HTTP;
    }

    logLine("ym_api_download: response status=%d size=%d\n",
            response.status_code, response.body_size);

    root = ym_json_parse(response.body, NULL);
    net_http_response_free(&response);
    memset(&response, 0, sizeof(response));

    if (!root) {
        logLine("ym_api_download: JSON parse failed\n");
        logger_flush();
        return YM_ERR_PARSE;
    }

    /* /resources/v2/file-info returns a flat JSON object directly at root
     * ({"trackId":...,"codec":"flac-mp4","urls":[...]}), while /get-file-info
     * wraps it inside result.downloadInfo. Support both cleanly. */
    result = cJSON_GetObjectItemCaseSensitive(root, "result");
    if (result && cJSON_IsObject(result)) {
        download_info = cJSON_GetObjectItemCaseSensitive(result, "downloadInfo");
        if (!download_info || !cJSON_IsObject(download_info)) {
            if (cJSON_GetObjectItemCaseSensitive(result, "codec") != NULL) {
                download_info = result;
            }
        }
    } else if (cJSON_GetObjectItemCaseSensitive(root, "codec") != NULL) {
        download_info = root;
    }

    if (!download_info || !cJSON_IsObject(download_info)) {
        logLine("ym_api_download: missing file-info payload\n");
        cJSON_Delete(root);
        logger_flush();
        return YM_ERR_PARSE;
    }

    codec = cJSON_GetObjectItemCaseSensitive(download_info, "codec");
    transport = cJSON_GetObjectItemCaseSensitive(download_info, "transport");
    bitrate = cJSON_GetObjectItemCaseSensitive(download_info, "bitrate");
    key = cJSON_GetObjectItemCaseSensitive(download_info, "key");

    if (!ym_json_string_nonempty(codec) ||
        !ym_codec_family_match(want_codec, codec->valuestring)) {
        cJSON *q = cJSON_GetObjectItemCaseSensitive(download_info, "quality");
        logLine("ym_api_download: rejected codec='%s' want_family=%s server_quality='%s' transports=%s\n",
                (codec && cJSON_IsString(codec) && codec->valuestring)
                    ? codec->valuestring : "(missing)",
                want_codec,
                (q && cJSON_IsString(q) && q->valuestring) ? q->valuestring : "?",
                transports);
        if (ym_json_string_nonempty(codec) &&
            strlen(codec->valuestring) < sizeof(out->codec)) {
            strncpy(out->codec, codec->valuestring, sizeof(out->codec) - 1);
        }
        cJSON_Delete(root);
        logger_flush();
        return YM_ERR_UNSUPPORTED;
    }

    {
        cJSON *quality_item = cJSON_GetObjectItemCaseSensitive(download_info, "quality");
        out->quality = audio_quality_parse(ym_json_string_nonempty(quality_item)
            ? quality_item->valuestring : NULL);
        if (out->quality == AUDIO_QUALITY_UNKNOWN) {
            logLine("ym_api_download: missing or invalid server quality\n");
            cJSON_Delete(root);
            return YM_ERR_PARSE;
        }
    }
    want_enc = (strcmp(transports, YM_FILE_INFO_TRANSPORTS_ENC) == 0);
    if (!ym_json_string_nonempty(transport) ||
        strcmp(transport->valuestring, want_enc ? "encraw" : "raw") != 0) {
        logLine("ym_api_download: rejected transport='%s'\n",
                (transport && cJSON_IsString(transport) && transport->valuestring) ? transport->valuestring : "(missing)");
        cJSON_Delete(root);
        logger_flush();
        return YM_ERR_UNSUPPORTED;
    }

    if (want_enc) {
        /* encraw: key — 32 hex-символа (AES-128), режим CTR, nonce = 0. */
        const char *hex = (key && cJSON_IsString(key)) ? key->valuestring : NULL;
        size_t i;
        if (!hex || strlen(hex) != 32) {
            logLine("ym_api_download: encraw key missing/bad len=%d\n",
                    hex ? (int)strlen(hex) : -1);
            cJSON_Delete(root);
            logger_flush();
            return YM_ERR_UNSUPPORTED;
        }
        for (i = 0; i < 16; i++) {
            unsigned int v = 0;
            char pair[3] = { hex[2 * i], hex[2 * i + 1], 0 };
            if (sscanf(pair, "%2x", &v) != 1) {
                logLine("ym_api_download: encraw key not hex\n");
                cJSON_Delete(root);
                logger_flush();
                return YM_ERR_UNSUPPORTED;
            }
            out->aes_key[i] = (unsigned char)v;
        }
    } else if (key && !cJSON_IsNull(key) && !(cJSON_IsString(key) && (!key->valuestring || key->valuestring[0] == '\0'))) {
        logLine("ym_api_download: rejected encrypted response key_present=1\n");
        cJSON_Delete(root);
        logger_flush();
        return YM_ERR_UNSUPPORTED;
    }

    if (bitrate && cJSON_IsNumber(bitrate)) {
        bitrate_kbps = bitrate->valueint;
    }

    url_node = cJSON_GetObjectItemCaseSensitive(download_info, "url");
    if (ym_json_string_nonempty(url_node)) {
        direct_url = url_node->valuestring;
    } else {
        cJSON *urls = cJSON_GetObjectItemCaseSensitive(download_info, "urls");
        if (urls && cJSON_IsArray(urls)) {
            cJSON *first = cJSON_GetArrayItem(urls, 0);
            if (ym_json_string_nonempty(first)) {
                direct_url = first->valuestring;
            }
        }
    }

    if (!direct_url || direct_url[0] == '\0') {
        logLine("ym_api_download: missing direct %s url\n", want_codec);
        cJSON_Delete(root);
        logger_flush();
        return YM_ERR_NOT_FOUND;
    }

    if (strlen(direct_url) >= sizeof(out->url)) {
        logLine("ym_api_download: direct %s URL too long (%u >= %u)\n",
                want_codec,
                (unsigned int)strlen(direct_url), (unsigned int)sizeof(out->url));
        cJSON_Delete(root);
        logger_flush();
        return YM_ERR_PARSE;
    }

    strncpy(out->url, direct_url, sizeof(out->url) - 1);
    out->url[sizeof(out->url) - 1] = '\0';
    /* Фактический кодек сервера (flac-mp4 / aac-mp4 / mp3). */
    snprintf(out->codec, sizeof(out->codec), "%s", codec->valuestring);
    strcpy(out->transport, want_enc ? "encraw" : "raw");
    out->bitrate_kbps = bitrate_kbps;
    out->encrypted = want_enc ? 1 : 0;
    logLine("ym_api_download: direct url ok family=%s codec=%s transport=%s bitrate=%d key=%s url_len=%u\n",
            want_codec, out->codec, out->transport,
            out->bitrate_kbps, want_enc ? "aes128-ctr" : "none",
            (unsigned int)strlen(out->url));
    cJSON_Delete(root);
    logger_flush();
    return YM_OK;
}

static int ym_should_fallback_status(YmStatus st)
{
    return st != YM_OK && st != YM_ERR_AUTH &&
           st != YM_ERR_CANCELLED && st != YM_ERR_NETWORK;
}

YmStatus ym_api_download_get_mp3_raw(YmApiContext *ctx,
                                     const char *track_id,
                                     const char *quality,
                                     YmDownloadVariant *out)
{
    YmStatus status = ym_download_fetch_variant(ctx, "resources/v2/file-info",
                                                YM_FILE_INFO_V2_SECRET,
                                                YM_ANDROID_CLIENT_HDR,
                                                track_id, quality,
                                                YM_FILE_INFO_CODECS_MP3,
                                                YM_FILE_INFO_CODECS_MP3,
                                                YM_FILE_INFO_TRANSPORTS,
                                                "mp3", out);
    if (ym_should_fallback_status(status)) {
        status = ym_download_fetch_variant(ctx, "get-file-info",
                                           YM_FILE_INFO_SECRET, NULL,
                                           track_id, quality,
                                           YM_FILE_INFO_CODECS_MP3,
                                           YM_FILE_INFO_CODECS_MP3,
                                           YM_FILE_INFO_TRANSPORTS,
                                           "mp3", out);
    }
    return status;
}

YmStatus ym_api_download_get_flac_raw(YmApiContext *ctx,
                                      const char *track_id,
                                      YmDownloadVariant *out)
{
    /* 1. New Android v2 endpoint with unencrypted raw transport (zero AES CPU load). */
    YmStatus status = ym_download_fetch_variant(ctx, "resources/v2/file-info",
                                                YM_FILE_INFO_V2_SECRET,
                                                YM_ANDROID_CLIENT_HDR,
                                                track_id, "lossless",
                                                YM_FILE_INFO_CODECS_FLAC,
                                                YM_FILE_INFO_CODECS_FLAC_NC,
                                                YM_FILE_INFO_TRANSPORTS,
                                                "flac", out);
    /* 2. Fallback: v1 /get-file-info with unencrypted raw (Android signing key). */
    if (ym_should_fallback_status(status)) {
        status = ym_download_fetch_variant(ctx, "get-file-info",
                                           YM_FILE_INFO_V2_SECRET,
                                           YM_ANDROID_CLIENT_HDR,
                                           track_id, "lossless",
                                           YM_FILE_INFO_CODECS_FLAC,
                                           YM_FILE_INFO_CODECS_FLAC_NC,
                                           YM_FILE_INFO_TRANSPORTS,
                                           "flac", out);
    }
    /* 3. Fallback: desktop /get-file-info raw, then encraw (AES-128-CTR). */
    if (ym_should_fallback_status(status)) {
        status = ym_download_fetch_variant(ctx, "get-file-info",
                                           YM_FILE_INFO_SECRET, NULL,
                                           track_id, "lossless",
                                           YM_FILE_INFO_CODECS_FLAC,
                                           YM_FILE_INFO_CODECS_FLAC_NC,
                                           YM_FILE_INFO_TRANSPORTS,
                                           "flac", out);
    }
    if (ym_should_fallback_status(status)) {
        status = ym_download_fetch_variant(ctx, "get-file-info",
                                           YM_FILE_INFO_SECRET, NULL,
                                           track_id, "lossless",
                                           YM_FILE_INFO_CODECS_FLAC,
                                           YM_FILE_INFO_CODECS_FLAC_NC,
                                           YM_FILE_INFO_TRANSPORTS_ENC,
                                           "flac", out);
    }
    return status;
}

YmStatus ym_api_download_get_aac_raw(YmApiContext *ctx,
                                     const char *track_id,
                                     const char *quality,
                                     YmDownloadVariant *out)
{
    YmStatus status = ym_download_fetch_variant(ctx, "resources/v2/file-info",
                                                YM_FILE_INFO_V2_SECRET,
                                                YM_ANDROID_CLIENT_HDR,
                                                track_id, quality,
                                                YM_FILE_INFO_CODECS_AAC,
                                                YM_FILE_INFO_CODECS_AAC,
                                                YM_FILE_INFO_TRANSPORTS,
                                                "aac", out);
    if (ym_should_fallback_status(status)) {
        status = ym_download_fetch_variant(ctx, "get-file-info",
                                           YM_FILE_INFO_SECRET, NULL,
                                           track_id, quality,
                                           YM_FILE_INFO_CODECS_AAC,
                                           YM_FILE_INFO_CODECS_AAC,
                                           YM_FILE_INFO_TRANSPORTS,
                                           "aac", out);
    }
    return status;
}
