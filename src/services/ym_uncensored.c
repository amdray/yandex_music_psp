/* «ЛЮДСКОЕ» Anti-Censorship & Lossless API Integration for Yandex Music PSP.
 *
 * Supports two seamless modes:
 *  1. Autonomous PSP mode (default, zero PC/server required):
 *     - Compact binary-searchable index (16 B/track in RAM) over TSV on Memory Stick
 *       (data/cache/uncensored_db.tsv, falling back to bundled assets/uncensored_db.tsv).
 *     - Low-priority background sync (6h TTL) from FkCensorData v2, FckCensorData,
 *       and YMliberty via cdn.jsdelivr.net / raw.githubusercontent.com.
 *     - Priority mirror selection (FLAC > jsDelivr/GitHub > HuggingFace) + auto jsDelivr mirror.
 *  2. Optional lyudskoe-api server mode (config/lyudskoe.cfg -> api_url=http://IP:8765):
 *     - Queries /v1/track/<id>/stream?quality=<lossless|hq|nq|lq>&uncensored=<1|0>.
 */
#include "services/ym_uncensored.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <pspiofilemgr.h>
#include <pspkernel.h>
#include <pspthreadman.h>
#include <cjson/cJSON.h>

#include "core/fs.h"
#include "core/json.h"
#include "core/logger.h"
#include "services/net_http.h"
#include "services/net_stack.h"
#include "services/net_tls.h"

#define LYUD_CFG_PATH           "config/lyudskoe.cfg"
#define LYUD_BUNDLED_TSV        "assets/uncensored_db.tsv"
#define LYUD_CACHE_TSV          "data/cache/uncensored_db.tsv"
#define LYUD_CACHE_TSV_TMP      "data/cache/uncensored_db.tmp"
#define LYUD_SYNC_STAMP_PATH    "data/cache/uncensored_sync.ts"
#define LYUD_FEED_TMP_PATH      "data/cache/uncensored_feed.tmp"
#define LYUD_SYNC_TTL_SEC       (6 * 3600)
#define LYUD_MAX_TRACKS         24000
#define LYUD_API_URL_MAX        256
#define LYUD_LINE_BUF_MAX       2048

typedef struct {
    uint64_t track_id;
    uint32_t offset;
    uint16_t length;
    uint16_t reserved;
} LyudIndexEntry;

static SceLwMutexWorkarea s_mutex;
static int s_mutex_ready = 0;
static volatile int s_enabled = 1;
static volatile int s_shutdown = 0;
static volatile int s_sync_started = 0;
static SceUID s_sync_thread = -1;

static char s_api_url[LYUD_API_URL_MAX];
static char s_active_tsv[128];
static LyudIndexEntry *s_index = NULL;
static int s_index_count = 0;

/* Parse leading decimal digits (stopping at ':' if composite "trackId:albumId"). */
static int parse_track_id_u64(const char *raw, uint64_t *out_id)
{
    uint64_t val = 0;
    int digits = 0;
    const char *p = raw;

    if (!p || !out_id) return 0;
    while (*p == ' ' || *p == '\t') p++;
    while (*p >= '0' && *p <= '9') {
        if (digits >= 19) return 0;
        val = val * 10ULL + (uint64_t)(*p - '0');
        digits++;
        p++;
    }
    if (digits == 0 || val == 0) return 0;
    if (*p != '\0' && *p != ':' && *p != '\t' && *p != '\r' && *p != '\n' && *p != ' ') {
        return 0;
    }
    *out_id = val;
    return 1;
}

static int cmp_index_entry(const void *a, const void *b)
{
    const LyudIndexEntry *ea = (const LyudIndexEntry *)a;
    const LyudIndexEntry *eb = (const LyudIndexEntry *)b;
    if (ea->track_id < eb->track_id) return -1;
    if (ea->track_id > eb->track_id) return 1;
    return 0;
}

static void lyud_trim_trailing(char *s)
{
    size_t n;
    if (!s) return;
    n = strlen(s);
    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n' ||
                     s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '/')) {
        s[--n] = '\0';
    }
}

static void lyud_load_config(void)
{
    char buf[512];
    SceUID fd;
    int got;
    char *line;

    s_enabled = 1;
    s_api_url[0] = '\0';

    fd = fs_open(LYUD_CFG_PATH, PSP_O_RDONLY, 0777);
    if (fd < 0) return;
    got = fs_read(fd, buf, (int)sizeof(buf) - 1);
    fs_close(fd);
    if (got <= 0) return;
    buf[got] = '\0';

    line = buf;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        size_t len;
        if (nl) *nl++ = '\0';
        len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' ' || line[len - 1] == '\t')) {
            line[--len] = '\0';
        }
        if (strncmp(line, "uncensored=", 11) == 0) {
            s_enabled = (line[11] != '0') ? 1 : 0;
        } else if (strncmp(line, "api_url=", 8) == 0) {
            const char *v = line + 8;
            while (*v == ' ' || *v == '\t') v++;
            if (strncmp(v, "http://", 7) == 0 || strncmp(v, "https://", 8) == 0) {
                snprintf(s_api_url, sizeof(s_api_url), "%s", v);
                lyud_trim_trailing(s_api_url);
            }
        }
        line = nl;
    }
}

static void lyud_save_config(void)
{
    char buf[384];
    int n;
    if (s_api_url[0]) {
        n = snprintf(buf, sizeof(buf), "uncensored=%d\napi_url=%s\n",
                     s_enabled ? 1 : 0, s_api_url);
    } else {
        n = snprintf(buf, sizeof(buf), "uncensored=%d\n", s_enabled ? 1 : 0);
    }
    if (n > 0 && n < (int)sizeof(buf)) {
        fs_write_deferred(LYUD_CFG_PATH, buf, (size_t)n);
    }
}

/* Stream-index a TSV file (trackId\turl1|url2\n) using only an 8 KB read buffer. */
static int lyud_build_index_from_tsv(const char *path,
                                     LyudIndexEntry **out_entries,
                                     int *out_count)
{
    SceUID fd;
    unsigned char *rbuf = NULL;
    LyudIndexEntry *arr = NULL;
    int cap = 0;
    int count = 0;
    uint32_t file_pos = 0;
    uint32_t line_start = 0;
    char id_buf[32];
    int id_len = 0;
    int saw_tab = 0;
    int line_too_long = 0;

    if (!path || !out_entries || !out_count) return -1;
    *out_entries = NULL;
    *out_count = 0;

    fd = fs_open(path, PSP_O_RDONLY, 0777);
    if (fd < 0) return -1;

    rbuf = (unsigned char *)malloc(8192);
    if (!rbuf) {
        fs_close(fd);
        return -1;
    }

    cap = 4096;
    arr = (LyudIndexEntry *)malloc((size_t)cap * sizeof(LyudIndexEntry));
    if (!arr) {
        free(rbuf);
        fs_close(fd);
        return -1;
    }

    for (;;) {
        int got = fs_read(fd, rbuf, 8192);
        int i;
        if (got < 0) {
            free(arr);
            free(rbuf);
            fs_close(fd);
            return -1;
        }
        for (i = 0; i <= got; i++) {
            int at_eof = (i == got);
            unsigned char ch = at_eof ? (unsigned char)'\n' : rbuf[i];
            if (at_eof && got > 0) break;
            if (ch == '\n') {
                uint32_t line_end = file_pos;
                uint32_t llen = line_end - line_start;
                if (saw_tab && !line_too_long && llen > 0 && llen < LYUD_LINE_BUF_MAX &&
                    id_len > 0 && count < LYUD_MAX_TRACKS) {
                    uint64_t tid = 0;
                    id_buf[id_len] = '\0';
                    if (parse_track_id_u64(id_buf, &tid)) {
                        if (count == cap) {
                            int ncap = cap * 2;
                            LyudIndexEntry *narr;
                            if (ncap > LYUD_MAX_TRACKS) ncap = LYUD_MAX_TRACKS;
                            narr = (LyudIndexEntry *)realloc(arr, (size_t)ncap * sizeof(LyudIndexEntry));
                            if (!narr) break;
                            arr = narr;
                            cap = ncap;
                        }
                        arr[count].track_id = tid;
                        arr[count].offset = line_start;
                        arr[count].length = (uint16_t)llen;
                        arr[count].reserved = 0;
                        count++;
                    }
                }
                if (at_eof) break;
                file_pos++;
                line_start = file_pos;
                id_len = 0;
                saw_tab = 0;
                line_too_long = 0;
                continue;
            }
            if (!saw_tab) {
                if (ch == '\t') {
                    saw_tab = 1;
                } else if (id_len < (int)sizeof(id_buf) - 1) {
                    id_buf[id_len++] = (char)ch;
                } else {
                    line_too_long = 1;
                }
            }
            file_pos++;
        }
        if (got == 0) break;
    }

    free(rbuf);
    fs_close(fd);
    if (count == 0) {
        free(arr);
        return -1;
    }
    qsort(arr, (size_t)count, sizeof(LyudIndexEntry), cmp_index_entry);

    /* Deduplicate sorted track_ids (keep first/latest entry). */
    {
        int w = 1;
        int r;
        for (r = 1; r < count; r++) {
            if (arr[r].track_id != arr[w - 1].track_id) {
                arr[w++] = arr[r];
            }
        }
        count = w;
    }

    /* Shrink to exact size to conserve PSP heap. */
    {
        LyudIndexEntry *shrunk = (LyudIndexEntry *)realloc(arr, (size_t)count * sizeof(LyudIndexEntry));
        if (shrunk) arr = shrunk;
    }

    *out_entries = arr;
    *out_count = count;
    return 0;
}

static void lyud_reload_catalog_locked(const char *path)
{
    LyudIndexEntry *entries = NULL;
    int count = 0;
    if (lyud_build_index_from_tsv(path, &entries, &count) != 0) {
        return;
    }
    if (s_index) free(s_index);
    s_index = entries;
    s_index_count = count;
    snprintf(s_active_tsv, sizeof(s_active_tsv), "%s", path);
    logLine("lyudskoe: indexed %d uncensored tracks from '%s' (%u KB RAM)\n",
            count, path, (unsigned)((size_t)count * sizeof(LyudIndexEntry) / 1024));
}

void ym_uncensored_init(void)
{
    if (!s_mutex_ready) {
        if (sceKernelCreateLwMutex(&s_mutex, "lyud_cat", 0, 0, NULL) == 0) {
            s_mutex_ready = 1;
        }
    }
    s_shutdown = 0;
    s_sync_started = 0;
    lyud_load_config();

    if (s_mutex_ready) sceKernelLockLwMutex(&s_mutex, 1, NULL);
    lyud_reload_catalog_locked(LYUD_CACHE_TSV);
    if (s_index_count == 0) {
        lyud_reload_catalog_locked(LYUD_BUNDLED_TSV);
    }
    if (s_mutex_ready) sceKernelUnlockLwMutex(&s_mutex, 1);

    logLine("lyudskoe: init enabled=%d catalog=%d api_server=%s\n",
            s_enabled ? 1 : 0, s_index_count,
            s_api_url[0] ? s_api_url : "none");
}

void ym_uncensored_shutdown(void)
{
    s_shutdown = 1;
    if (s_sync_thread >= 0) {
        SceUInt timeout = 3000000U;
        sceKernelWaitThreadEnd(s_sync_thread, &timeout);
        sceKernelDeleteThread(s_sync_thread);
        s_sync_thread = -1;
    }
    if (s_mutex_ready) sceKernelLockLwMutex(&s_mutex, 1, NULL);
    if (s_index) {
        free(s_index);
        s_index = NULL;
    }
    s_index_count = 0;
    s_active_tsv[0] = '\0';
    if (s_mutex_ready) {
        sceKernelUnlockLwMutex(&s_mutex, 1);
        sceKernelDeleteLwMutex(&s_mutex);
        s_mutex_ready = 0;
    }
}

int ym_uncensored_enabled(void)
{
    return s_enabled != 0;
}

void ym_uncensored_set_enabled(int enabled)
{
    int nv = enabled ? 1 : 0;
    if (s_enabled == nv) return;
    s_enabled = nv;
    lyud_save_config();
    logLine("lyudskoe: anti-censorship %s\n", nv ? "ON" : "OFF");
}

int ym_uncensored_has_api_server(void)
{
    return s_api_url[0] != '\0';
}

int ym_uncensored_catalog_count(void)
{
    int c;
    if (s_mutex_ready) sceKernelLockLwMutex(&s_mutex, 1, NULL);
    c = s_index_count;
    if (s_mutex_ready) sceKernelUnlockLwMutex(&s_mutex, 1);
    return c;
}

static int lyud_bsearch_locked(uint64_t tid)
{
    int lo = 0;
    int hi = s_index_count - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        uint64_t mid_id = s_index[mid].track_id;
        if (mid_id == tid) return mid;
        if (mid_id < tid) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

int ym_uncensored_has_track(const char *track_id)
{
    uint64_t tid = 0;
    int found = 0;
    if (!parse_track_id_u64(track_id, &tid)) return 0;
    if (s_mutex_ready) sceKernelLockLwMutex(&s_mutex, 1, NULL);
    if (s_index && s_index_count > 0) {
        found = lyud_bsearch_locked(tid) >= 0;
    }
    if (s_mutex_ready) sceKernelUnlockLwMutex(&s_mutex, 1);
    return found;
}

/* Score mirrors so fastest & highest-fidelity sources are tried first. */
static int lyud_score_mirror(const char *url)
{
    int score = 20;
    if (!url || !url[0]) return -1;
    if (strstr(url, ".flac") || strstr(url, "/flac") || strstr(url, "lossless")) {
        score += 100;
    } else if (strstr(url, ".m4a") || strstr(url, ".mp4") || strstr(url, "aac")) {
        score += 15;
    }
    if (strstr(url, "cdn.jsdelivr.net")) {
        score += 40;
    } else if (strstr(url, "raw.githubusercontent.com/fcensor-data/")) {
        score += 35;
    } else if (strstr(url, "raw.githubusercontent.com/Hazzz895/")) {
        score += 30;
    } else if (strstr(url, "raw.githubusercontent.com/")) {
        score += 25;
    } else if (strstr(url, "huggingface.co")) {
        score -= 10; /* often slow/blocked in RU without proxy */
    }
    return score;
}

/* Convert https://raw.githubusercontent.com/<user>/<repo>/refs/heads/<branch>/<path>
 * (or /<user>/<repo>/<branch>/<path>) to https://cdn.jsdelivr.net/gh/<user>/<repo>@<branch>/<path>. */
static int lyud_build_jsdelivr_mirror(const char *raw_url, char *out, size_t out_sz)
{
    static const char kRawPrefix[] = "https://raw.githubusercontent.com/";
    const char *p;
    const char *s1;
    const char *s2;
    const char *branch_start;
    const char *s3;
    int n;

    if (!raw_url || strncmp(raw_url, kRawPrefix, sizeof(kRawPrefix) - 1) != 0) {
        return -1;
    }
    p = raw_url + sizeof(kRawPrefix) - 1;
    s1 = strchr(p, '/');
    if (!s1 || s1 == p) return -1;
    s2 = strchr(s1 + 1, '/');
    if (!s2 || s2 == s1 + 1) return -1;

    branch_start = s2 + 1;
    if (strncmp(branch_start, "refs/heads/", 11) == 0) {
        branch_start += 11;
    }
    s3 = strchr(branch_start, '/');
    if (!s3 || s3 == branch_start) return -1;

    n = snprintf(out, out_sz, "https://cdn.jsdelivr.net/gh/%.*s@%.*s%s",
                 (int)(s2 - p), p,
                 (int)(s3 - branch_start), branch_start,
                 s3);
    return (n > 0 && (size_t)n < out_sz) ? 0 : -1;
}

typedef struct {
    char url[1024];
    int score;
} MirrorCand;

static int lyud_cand_exists(const MirrorCand *cands, int count, const char *url)
{
    int i;
    for (i = 0; i < count; i++) {
        if (strcmp(cands[i].url, url) == 0) return 1;
    }
    return 0;
}

int ym_uncensored_get_mirrors(const char *track_id,
                              char out_urls[][1024],
                              int max_urls)
{
    uint64_t tid = 0;
    uint32_t off = 0;
    uint16_t len = 0;
    char tsv_path[128];
    char *line = NULL;
    char *jsd = NULL;
    SceUID fd;
    int got;
    char *tab;
    char *p;
    MirrorCand *cands = NULL;
    int cand_count = 0;
    int i, j, out_n = 0;

    if (!out_urls || max_urls <= 0 || !parse_track_id_u64(track_id, &tid)) {
        return 0;
    }

    tsv_path[0] = '\0';
    if (s_mutex_ready) sceKernelLockLwMutex(&s_mutex, 1, NULL);
    if (s_index && s_index_count > 0 && s_active_tsv[0]) {
        int idx = lyud_bsearch_locked(tid);
        if (idx >= 0) {
            off = s_index[idx].offset;
            len = s_index[idx].length;
            snprintf(tsv_path, sizeof(tsv_path), "%s", s_active_tsv);
        }
    }
    if (s_mutex_ready) sceKernelUnlockLwMutex(&s_mutex, 1);

    if (!tsv_path[0] || len == 0 || len >= LYUD_LINE_BUF_MAX) {
        return 0;
    }

    line = (char *)malloc(LYUD_LINE_BUF_MAX);
    jsd = (char *)malloc(1024);
    cands = (MirrorCand *)malloc(12 * sizeof(MirrorCand));
    if (!line || !jsd || !cands) {
        free(line);
        free(jsd);
        free(cands);
        return 0;
    }

    fd = fs_open(tsv_path, PSP_O_RDONLY, 0777);
    if (fd < 0) goto done;
    if (fs_lseek(fd, (SceOff)off, PSP_SEEK_SET) < 0) {
        fs_close(fd);
        goto done;
    }
    got = fs_read(fd, line, (int)len);
    fs_close(fd);
    if (got <= 0) goto done;
    line[got] = '\0';
    while (got > 0 && (line[got - 1] == '\r' || line[got - 1] == '\n')) {
        line[--got] = '\0';
    }

    tab = strchr(line, '\t');
    if (!tab) goto done;
    p = tab + 1;

    while (p && *p && cand_count < 12) {
        char *bar = strchr(p, '|');
        size_t ulen;
        if (bar) *bar = '\0';
        while (*p == ' ' || *p == '\t') p++;
        ulen = strlen(p);
        while (ulen > 0 && (p[ulen - 1] == ' ' || p[ulen - 1] == '\t')) p[--ulen] = '\0';
        if (ulen > 8 && ulen < sizeof(cands[0].url) &&
            (strncmp(p, "https://", 8) == 0 || strncmp(p, "http://", 7) == 0)) {
            if (!lyud_cand_exists(cands, cand_count, p)) {
                snprintf(cands[cand_count].url, sizeof(cands[cand_count].url), "%s", p);
                cands[cand_count].score = lyud_score_mirror(p);
                cand_count++;
            }
            if (cand_count < 12) {
                if (lyud_build_jsdelivr_mirror(p, jsd, 1024) == 0 &&
                    !lyud_cand_exists(cands, cand_count, jsd)) {
                    snprintf(cands[cand_count].url, sizeof(cands[cand_count].url), "%s", jsd);
                    /* Slightly below direct raw_gh_track if raw works fast, above HF */
                    cands[cand_count].score = lyud_score_mirror(p) - 2;
                    cand_count++;
                }
            }
        }
        p = bar ? (bar + 1) : NULL;
    }

    /* Sort descending by score (stable insertion sort). */
    for (i = 1; i < cand_count; i++) {
        MirrorCand key = cands[i];
        j = i - 1;
        while (j >= 0 && cands[j].score < key.score) {
            cands[j + 1] = cands[j];
            j--;
        }
        cands[j + 1] = key;
    }

    out_n = cand_count < max_urls ? cand_count : max_urls;
    for (i = 0; i < out_n; i++) {
        memcpy(out_urls[i], cands[i].url, 1024);
        out_urls[i][1023] = '\0';
    }
done:
    free(line);
    free(jsd);
    free(cands);
    return out_n;
}

/* ---------------- Optional lyudskoe-api server integration ---------------- */

YmStatus ym_uncensored_resolve_api(const char *track_id,
                                   const char *oauth_token,
                                   DownloadSettings settings,
                                   YmDownloadVariant *out)
{
    char url[512];
    const char *q;
    NetHttpResponse resp;
    cJSON *root = NULL;
    cJSON *stream_url;
    cJSON *codec_node;
    cJSON *quality_node;
    cJSON *bitrate_node;
    cJSON *source_node;
    int rc;

    if (!s_api_url[0] || !track_id || !track_id[0] || !out) {
        return YM_ERR_NOT_FOUND;
    }
    memset(out, 0, sizeof(*out));

    q = (settings.codec == DOWNLOAD_CODEC_FLAC)
        ? "lossless" : download_quality_name(settings.quality);
    if (!q) q = "hq";

    snprintf(url, sizeof(url), "%s/v1/track/%s/stream?quality=%s&uncensored=%d",
             s_api_url, track_id, q, s_enabled ? 1 : 0);

    logLine("lyudskoe: api query %s\n", url);
    memset(&resp, 0, sizeof(resp));
    rc = http_request(&(HttpRequest){
        .method = HTTP_GET,
        .url = url,
        .token = (oauth_token && oauth_token[0]) ? oauth_token : NULL,
        .no_client_header = 1,
        .initial_buffer = HTTP_TLS_BUFFER_SMALL
    }, &resp);
    if (rc != 0) {
        net_http_response_free(&resp);
        if (rc == NET_HTTP_STREAM_CANCELLED) return YM_ERR_CANCELLED;
        return YM_ERR_NOT_FOUND;
    }
    if (resp.status_code != 200 || !resp.body || resp.body_size <= 0) {
        logLine("lyudskoe: api HTTP %d\n", resp.status_code);
        net_http_response_free(&resp);
        return YM_ERR_NOT_FOUND;
    }

    root = ym_json_parse(resp.body, NULL);
    net_http_response_free(&resp);
    if (!root) return YM_ERR_NOT_FOUND;

    stream_url = cJSON_GetObjectItemCaseSensitive(root, "url");
    if (!stream_url || !cJSON_IsString(stream_url) || !stream_url->valuestring ||
        !stream_url->valuestring[0] || strlen(stream_url->valuestring) >= sizeof(out->url)) {
        cJSON_Delete(root);
        return YM_ERR_NOT_FOUND;
    }

    codec_node = cJSON_GetObjectItemCaseSensitive(root, "codec");
    quality_node = cJSON_GetObjectItemCaseSensitive(root, "quality");
    bitrate_node = cJSON_GetObjectItemCaseSensitive(root, "bitrateKbps");
    if (!bitrate_node) bitrate_node = cJSON_GetObjectItemCaseSensitive(root, "bitrate");
    source_node = cJSON_GetObjectItemCaseSensitive(root, "source");

    snprintf(out->url, sizeof(out->url), "%s", stream_url->valuestring);
    snprintf(out->codec, sizeof(out->codec), "%s",
             (codec_node && cJSON_IsString(codec_node) && codec_node->valuestring)
                 ? codec_node->valuestring : "mp3");
    snprintf(out->transport, sizeof(out->transport), "raw");
    out->bitrate_kbps = (bitrate_node && cJSON_IsNumber(bitrate_node)) ? bitrate_node->valueint : 0;
    out->quality = audio_quality_parse(
        (quality_node && cJSON_IsString(quality_node) && quality_node->valuestring)
            ? quality_node->valuestring : q);
    if (out->quality == AUDIO_QUALITY_UNKNOWN) {
        out->quality = (strcmp(out->codec, "flac") == 0 || strcmp(out->codec, "flac-mp4") == 0)
            ? AUDIO_QUALITY_LOSSLESS : AUDIO_QUALITY_HQ;
    }
    out->encrypted = 0;
    out->is_uncensored = (source_node && cJSON_IsString(source_node) && source_node->valuestring &&
                          strstr(source_node->valuestring, "yandex") == NULL) ? 1 : 0;

    logLine("lyudskoe: api resolved track='%s' codec=%s br=%d uncensored=%d\n",
            track_id, out->codec, out->bitrate_kbps, out->is_uncensored);
    cJSON_Delete(root);
    return YM_OK;
}

/* ---------------- Low-RAM background online catalog sync ---------------- */

typedef struct {
    uint64_t track_id;
    char *urls; /* pipe-separated */
} SyncItem;

typedef struct {
    SyncItem *items;
    int count;
    int cap;
} SyncMap;

static void sync_map_free(SyncMap *m)
{
    int i;
    if (!m) return;
    for (i = 0; i < m->count; i++) {
        free(m->items[i].urls);
    }
    free(m->items);
    m->items = NULL;
    m->count = 0;
    m->cap = 0;
}

static int cmp_sync_item(const void *a, const void *b)
{
    const SyncItem *sa = (const SyncItem *)a;
    const SyncItem *sb = (const SyncItem *)b;
    if (sa->track_id < sb->track_id) return -1;
    if (sa->track_id > sb->track_id) return 1;
    return 0;
}

static void sync_map_add(SyncMap *m, uint64_t tid, const char *url)
{
    int i;
    size_t ulen;
    if (!m || tid == 0 || !url) return;
    ulen = strlen(url);
    if (ulen < 10 || ulen > 900) return;
    if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) return;

    /* Linear probe over recent / existing items; for small feeds ~4k we keep it fast
     * by checking tail first, then binary search after periodic sorts if needed. */
    for (i = m->count - 1; i >= 0; i--) {
        if (m->items[i].track_id == tid) {
            size_t old_len = strlen(m->items[i].urls);
            char *nu;
            if (strstr(m->items[i].urls, url) != NULL) return;
            if (old_len + 1 + ulen >= LYUD_LINE_BUF_MAX - 32) return;
            nu = (char *)realloc(m->items[i].urls, old_len + 1 + ulen + 1);
            if (!nu) return;
            nu[old_len] = '|';
            memcpy(nu + old_len + 1, url, ulen + 1);
            m->items[i].urls = nu;
            return;
        }
    }
    if (m->count >= LYUD_MAX_TRACKS) return;
    if (m->count == m->cap) {
        int ncap = m->cap ? m->cap * 2 : 2048;
        SyncItem *ni;
        if (ncap > LYUD_MAX_TRACKS) ncap = LYUD_MAX_TRACKS;
        ni = (SyncItem *)realloc(m->items, (size_t)ncap * sizeof(SyncItem));
        if (!ni) return;
        m->items = ni;
        m->cap = ncap;
    }
    m->items[m->count].urls = (char *)malloc(ulen + 1);
    if (!m->items[m->count].urls) return;
    memcpy(m->items[m->count].urls, url, ulen + 1);
    m->items[m->count].track_id = tid;
    m->count++;
}

/* Load existing TSV (bundled or cached) into SyncMap so offline entries are never lost. */
static void sync_map_load_tsv(SyncMap *m, const char *path)
{
    SceUID fd;
    char *buf;
    int got;
    SceIoStat st;
    char *line;

    memset(&st, 0, sizeof(st));
    if (fs_getstat(path, &st) != 0 || st.st_size <= 0 || st.st_size > 2 * 1024 * 1024) {
        return;
    }
    buf = (char *)malloc((size_t)st.st_size + 1);
    if (!buf) return;
    fd = fs_open(path, PSP_O_RDONLY, 0777);
    if (fd < 0) { free(buf); return; }
    got = fs_read(fd, buf, (int)st.st_size);
    fs_close(fd);
    if (got <= 0) { free(buf); return; }
    buf[got] = '\0';

    line = buf;
    while (line && *line && !s_shutdown) {
        char *nl = strchr(line, '\n');
        char *tab;
        uint64_t tid = 0;
        if (nl) *nl++ = '\0';
        tab = strchr(line, '\t');
        if (tab) {
            char *p;
            *tab = '\0';
            if (parse_track_id_u64(line, &tid)) {
                p = tab + 1;
                while (p && *p) {
                    char *bar = strchr(p, '|');
                    size_t l;
                    if (bar) *bar = '\0';
                    l = strlen(p);
                    while (l > 0 && (p[l - 1] == '\r' || p[l - 1] == ' ')) p[--l] = '\0';
                    sync_map_add(m, tid, p);
                    p = bar ? (bar + 1) : NULL;
                }
            }
        }
        line = nl;
    }
    free(buf);
}

/* Parse simple {"tracks": {"12345": "https://..."}} JSON file without DOM allocation. */
static int sync_parse_simple_tracks_file(SyncMap *m, const char *path)
{
    SceUID fd;
    SceIoStat st;
    char *buf;
    int got;
    char *p;
    int added = 0;

    memset(&st, 0, sizeof(st));
    if (fs_getstat(path, &st) != 0 || st.st_size <= 0 || st.st_size > 1024 * 1024) return 0;
    buf = (char *)malloc((size_t)st.st_size + 1);
    if (!buf) return 0;
    fd = fs_open(path, PSP_O_RDONLY, 0777);
    if (fd < 0) { free(buf); return 0; }
    got = fs_read(fd, buf, (int)st.st_size);
    fs_close(fd);
    if (got <= 0) { free(buf); return 0; }
    buf[got] = '\0';

    p = buf;
    while ((p = strchr(p, '"')) != NULL && !s_shutdown) {
        char *k_end = strchr(p + 1, '"');
        uint64_t tid = 0;
        if (!k_end) break;
        if (k_end > p + 1 && k_end - (p + 1) <= 19) {
            char kbuf[24];
            size_t klen = (size_t)(k_end - (p + 1));
            memcpy(kbuf, p + 1, klen);
            kbuf[klen] = '\0';
            if (parse_track_id_u64(kbuf, &tid)) {
                char *q = k_end + 1;
                while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
                if (*q == ':') {
                    q++;
                    while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
                    if (*q == '"') {
                        char *v_end = strchr(q + 1, '"');
                        if (v_end && (size_t)(v_end - (q + 1)) < 900) {
                            char ubuf[920];
                            size_t ulen = (size_t)(v_end - (q + 1));
                            memcpy(ubuf, q + 1, ulen);
                            ubuf[ulen] = '\0';
                            if (strncmp(ubuf, "https://", 8) == 0 || strncmp(ubuf, "http://", 7) == 0) {
                                sync_map_add(m, tid, ubuf);
                                added++;
                            }
                            p = v_end + 1;
                            continue;
                        }
                    }
                }
            }
        }
        p = k_end + 1;
    }
    free(buf);
    return added;
}

/* Parse FkCensorData list_v2.json by scanning ONLY the "tracksStorages" section. */
static int sync_parse_fkcensor_v2_file(SyncMap *m, const char *path)
{
    SceUID fd;
    SceIoStat st;
    char *buf;
    int got;
    char *pos;
    int added = 0;

    memset(&st, 0, sizeof(st));
    if (fs_getstat(path, &st) != 0 || st.st_size <= 0 || st.st_size > 2 * 1024 * 1024) return 0;
    buf = (char *)malloc((size_t)st.st_size + 1);
    if (!buf) return 0;
    fd = fs_open(path, PSP_O_RDONLY, 0777);
    if (fd < 0) { free(buf); return 0; }
    got = fs_read(fd, buf, (int)st.st_size);
    fs_close(fd);
    if (got <= 0) { free(buf); return 0; }
    buf[got] = '\0';

    pos = buf;
    while ((pos = strstr(pos, "\"urlTemplate\"")) != NULL && !s_shutdown) {
        char *colon = strchr(pos + 13, ':');
        char *q1;
        char *q2;
        char tpl[512];
        char *pct;
        char *next_tpl;
        char *ids_pos;
        size_t tlen;

        if (!colon) break;
        q1 = strchr(colon, '"');
        if (!q1) break;
        q2 = strchr(q1 + 1, '"');
        if (!q2) break;
        tlen = (size_t)(q2 - (q1 + 1));
        pos = q2 + 1;
        if (tlen < 12 || tlen >= sizeof(tpl)) continue;
        memcpy(tpl, q1 + 1, tlen);
        tpl[tlen] = '\0';
        pct = strstr(tpl, "%%");
        if (!pct) continue;

        next_tpl = strstr(pos, "\"urlTemplate\"");
        ids_pos = strstr(pos, "\"trackIds\"");
        if (ids_pos && (!next_tpl || ids_pos < next_tpl)) {
            char *arr_open = strchr(ids_pos + 10, '[');
            char *arr_close = arr_open ? strchr(arr_open, ']') : NULL;
            if (arr_open && arr_close && (!next_tpl || arr_close < next_tpl)) {
                char *scan = arr_open + 1;
                while (scan < arr_close) {
                    if (*scan >= '0' && *scan <= '9') {
                        char id_s[24];
                        int il = 0;
                        uint64_t tid = 0;
                        while (scan < arr_close && *scan >= '0' && *scan <= '9' && il < 20) {
                            id_s[il++] = *scan++;
                        }
                        id_s[il] = '\0';
                        if (parse_track_id_u64(id_s, &tid)) {
                            char full_url[600];
                            int n = snprintf(full_url, sizeof(full_url), "%.*s%s%s",
                                             (int)(pct - tpl), tpl, id_s, pct + 2);
                            if (n > 0 && (size_t)n < sizeof(full_url)) {
                                sync_map_add(m, tid, full_url);
                                added++;
                            }
                        }
                    } else {
                        scan++;
                    }
                }
            }
        }
    }

    free(buf);
    return added;
}

static int sync_download_with_fallback(const char *url1, const char *url2, const char *dest)
{
    int rc;
    fs_remove(dest);
    rc = http_stream(&(HttpRequest){
        .method = HTTP_GET,
        .url = url1,
        .no_client_header = 1,
        .identity_encoding = 1,
        .user_agent = "YandexMusicPSP/1.0"
    }, &(HttpSink){ .file_path = dest });
    if (rc == 0) return 0;
    if (s_shutdown || !url2) return rc;
    fs_remove(dest);
    return http_stream(&(HttpRequest){
        .method = HTTP_GET,
        .url = url2,
        .no_client_header = 1,
        .identity_encoding = 1,
        .user_agent = "YandexMusicPSP/1.0"
    }, &(HttpSink){ .file_path = dest });
}

static int lyud_sync_is_fresh(void)
{
    char buf[32];
    SceUID fd;
    int got;
    long ts = 0;
    time_t now = time(NULL);
    if (now < 1700000000L) return 0;
    fd = fs_open(LYUD_SYNC_STAMP_PATH, PSP_O_RDONLY, 0777);
    if (fd < 0) return 0;
    got = fs_read(fd, buf, (int)sizeof(buf) - 1);
    fs_close(fd);
    if (got <= 0) return 0;
    buf[got] = '\0';
    ts = strtol(buf, NULL, 10);
    return (ts > 0 && (now - ts) >= 0 && (now - ts) < LYUD_SYNC_TTL_SEC);
}

static int lyud_sync_worker(SceSize args, void *argp)
{
    SyncMap map;
    int fetched = 0;
    SceUID out_fd;
    int i;
    (void)args;
    (void)argp;

    net_tls_cancel_bind(&s_shutdown);
    /* Wait briefly so startup playlists & active track have priority over catalog sync. */
    for (i = 0; i < 40 && !s_shutdown; i++) {
        sceKernelDelayThread(100 * 1000);
    }
    if (s_shutdown || !net_stack_is_ready()) {
        net_tls_cancel_unbind();
        return 0;
    }

    if (lyud_sync_is_fresh()) {
        logLine("lyudskoe: catalog cache fresh (<6h), skip online sync\n");
        net_tls_cancel_unbind();
        return 0;
    }

    logLine("lyudskoe: starting background catalog sync...\n");
    memset(&map, 0, sizeof(map));
    sync_map_load_tsv(&map, LYUD_BUNDLED_TSV);
    sync_map_load_tsv(&map, LYUD_CACHE_TSV);

    if (!s_shutdown &&
        sync_download_with_fallback(
            "https://cdn.jsdelivr.net/gh/fcensor-data/FkCensorData@main/list_v2.json",
            "https://raw.githubusercontent.com/fcensor-data/FkCensorData/refs/heads/main/list_v2.json",
            LYUD_FEED_TMP_PATH) == 0) {
        int n = sync_parse_fkcensor_v2_file(&map, LYUD_FEED_TMP_PATH);
        logLine("lyudskoe: synced fkcensor_v2 entries=%d\n", n);
        if (n > 0) fetched++;
    }

    if (!s_shutdown &&
        sync_download_with_fallback(
            "https://cdn.jsdelivr.net/gh/Hazzz895/FckCensorData@main/list.json",
            "https://raw.githubusercontent.com/Hazzz895/FckCensorData/refs/heads/main/list.json",
            LYUD_FEED_TMP_PATH) == 0) {
        int n = sync_parse_simple_tracks_file(&map, LYUD_FEED_TMP_PATH);
        logLine("lyudskoe: synced fckcensor_legacy entries=%d\n", n);
        if (n > 0) fetched++;
    }

    if (!s_shutdown &&
        sync_download_with_fallback(
            "https://cdn.jsdelivr.net/gh/gagayhhad-tech/ym-liberty-db@main/list.json",
            "https://raw.githubusercontent.com/gagayhhad-tech/ym-liberty-db/refs/heads/main/list.json",
            LYUD_FEED_TMP_PATH) == 0) {
        int n = sync_parse_simple_tracks_file(&map, LYUD_FEED_TMP_PATH);
        logLine("lyudskoe: synced ym_liberty entries=%d\n", n);
        if (n > 0) fetched++;
    }

    fs_remove(LYUD_FEED_TMP_PATH);

    if (!s_shutdown && fetched > 0 && map.count > 0) {
        qsort(map.items, (size_t)map.count, sizeof(SyncItem), cmp_sync_item);
        fs_ensure_dir(LYUD_CACHE_TSV_TMP);
        out_fd = fs_open(LYUD_CACHE_TSV_TMP, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
        if (out_fd >= 0) {
            char *line_buf = (char *)malloc(LYUD_LINE_BUF_MAX);
            int ok = (line_buf != NULL);
            for (i = 0; ok && i < map.count && !s_shutdown; i++) {
                int n = snprintf(line_buf, LYUD_LINE_BUF_MAX, "%llu\t%s\n",
                                 (unsigned long long)map.items[i].track_id,
                                 map.items[i].urls);
                if (n > 0 && n < LYUD_LINE_BUF_MAX) {
                    if (fs_write(out_fd, line_buf, n) != n) {
                        ok = 0;
                        break;
                    }
                }
            }
            free(line_buf);
            fs_close(out_fd);
            if (ok && !s_shutdown) {
                char ts_buf[32];
                int tlen;
                fs_remove(LYUD_CACHE_TSV);
                if (fs_rename(LYUD_CACHE_TSV_TMP, LYUD_CACHE_TSV) == 0) {
                    tlen = snprintf(ts_buf, sizeof(ts_buf), "%ld\n", (long)time(NULL));
                    if (tlen > 0) {
                        fs_write_deferred(LYUD_SYNC_STAMP_PATH, ts_buf, (size_t)tlen);
                    }
                    if (s_mutex_ready) sceKernelLockLwMutex(&s_mutex, 1, NULL);
                    lyud_reload_catalog_locked(LYUD_CACHE_TSV);
                    if (s_mutex_ready) sceKernelUnlockLwMutex(&s_mutex, 1);
                }
            } else {
                fs_remove(LYUD_CACHE_TSV_TMP);
            }
        }
    }

    sync_map_free(&map);
    net_tls_cancel_unbind();
    return 0;
}

void ym_uncensored_maybe_start_sync(void)
{
    SceUID thid;
    if (s_shutdown || s_sync_started || !s_enabled || !net_stack_is_ready()) {
        return;
    }
    s_sync_started = 1;
    thid = sceKernelCreateThread("lyud_sync", lyud_sync_worker, 0x28, 64 * 1024, 0, NULL);
    if (thid >= 0) {
        if (sceKernelStartThread(thid, 0, NULL) == 0) {
            s_sync_thread = thid;
        } else {
            sceKernelDeleteThread(thid);
        }
    }
}

/* Synthetic removed-track IDs live >= 1000000000ULL and cannot be hydrated by Yandex POST /tracks. */
#define LYUD_MAX_REAL_YANDEX_ID 1000000000ULL

static int lyud_real_count_locked(void)
{
    int lo = 0;
    int hi = s_index_count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (s_index[mid].track_id < LYUD_MAX_REAL_YANDEX_ID) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

int ym_uncensored_browsable_count(void)
{
    int n = 0;
    if (s_mutex_ready) sceKernelLockLwMutex(&s_mutex, 1, NULL);
    if (s_index) n = lyud_real_count_locked();
    if (s_mutex_ready) sceKernelUnlockLwMutex(&s_mutex, 1);
    return n;
}

int ym_uncensored_copy_page(int offset, TrackRef *out_refs, int max_count)
{
    int written = 0;
    int i;

    if (!out_refs || max_count <= 0 || offset < 0) return 0;
    if (s_mutex_ready) sceKernelLockLwMutex(&s_mutex, 1, NULL);
    if (s_index) {
        int real_n = lyud_real_count_locked();
        /* Iterate newest real Yandex track IDs first. */
        for (i = 0; i < max_count && offset + i < real_n; i++) {
            int idx = real_n - 1 - (offset + i);
            memset(&out_refs[written], 0, sizeof(out_refs[written]));
            snprintf(out_refs[written].id, sizeof(out_refs[written].id),
                     "%llu", (unsigned long long)s_index[idx].track_id);
            written++;
        }
    }
    if (s_mutex_ready) sceKernelUnlockLwMutex(&s_mutex, 1);
    return written;
}

int ym_uncensored_copy_random(TrackRef *out_refs, int max_count, unsigned int seed)
{
    int written = 0;
    unsigned int rng = seed ? seed : 0x51A7BEEFu;

    if (!out_refs || max_count <= 0) return 0;
    if (s_mutex_ready) sceKernelLockLwMutex(&s_mutex, 1, NULL);
    if (s_index) {
        int real_n = lyud_real_count_locked();
        int want = max_count < real_n ? max_count : real_n;
        int attempts = want * 4;
        while (written < want && attempts-- > 0) {
            int idx;
            char idbuf[TRACK_ID_SIZE];
            int dup = 0;
            int k;
            rng = rng * 1664525u + 1013904223u;
            idx = (int)((rng >> 8) % (unsigned int)real_n);
            snprintf(idbuf, sizeof(idbuf), "%llu",
                     (unsigned long long)s_index[idx].track_id);
            for (k = 0; k < written; k++) {
                if (strcmp(out_refs[k].id, idbuf) == 0) {
                    dup = 1;
                    break;
                }
            }
            if (!dup) {
                memset(&out_refs[written], 0, sizeof(out_refs[written]));
                snprintf(out_refs[written].id, sizeof(out_refs[written].id), "%s", idbuf);
                written++;
            }
        }
    }
    if (s_mutex_ready) sceKernelUnlockLwMutex(&s_mutex, 1);
    return written;
}
