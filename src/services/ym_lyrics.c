/* Song lyrics service for Yandex Music PSP.
 *
 * Fetches synced (LRC) and plain lyrics asynchronously with Memory Stick cache:
 *  - Normal tracks: Yandex Music /tracks/{id}/lyrics (HMAC-SHA256) -> LRCLIB fallback
 *  - Uncensored tracks (when anti-censorship is active): LRCLIB first (uncensored!) -> Yandex fallback
 *  - Disk cache: data/cache/lyrics/<track_id>.lrc (instant offline reload)
 *  - Config: config/lyrics.cfg (enabled=0|1)
 */
#include <sys/select.h>
#include <curl/curl.h>
#include "services/ym_lyrics.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <pspthreadman.h>
#include <mbedtls/base64.h>
#include <mbedtls/md.h>
#include <cjson/cJSON.h>

#include "core/fs.h"
#include "core/json.h"
#include "core/logger.h"
#include "services/audio_cache.h"
#include "services/net_http.h"
#include "services/net_tls.h"
#include "services/token_loader.h"
#include "services/ym_uncensored.h"

#define LYRICS_CFG_PATH       "config/lyrics.cfg"
#define LYRICS_CACHE_DIR      "data/cache/lyrics"
#define LYRICS_HMAC_SECRET    "p93jhgh689SBReK6ghtw62"
#define LYRICS_ANDROID_CLIENT "YandexMusicAndroid/24026621"
#define LYRICS_UA             "YandexMusicPSP/1.0 (https://github.com/amdray/yandex_music_psp)"
#define LYRICS_RAW_MAX        (32 * 1024)

static SceLwMutexWorkarea s_mutex;
static int s_mutex_ready = 0;
static volatile int s_mode = YM_LYRICS_MODE_ON;
static volatile int s_cancel = 0;
static volatile int s_shutdown = 0;
static SceUID s_thread = -1;

/* Worker request parameters (copied before starting thread). */
static char s_req_track_id[TRACK_ID_SIZE];
static char s_req_title[256];
static char s_req_artist[256];
static int  s_req_duration_ms = 0;
static int  s_req_gen = 0;
static volatile int s_active_gen = 0;

/* Shared published lyrics state (protected by s_mutex). */
static YmLyricsSnapshot s_snap;

static void lyrics_lock(void)
{
    if (s_mutex_ready) sceKernelLockLwMutex(&s_mutex, 1, NULL);
}

static void lyrics_unlock(void)
{
    if (s_mutex_ready) sceKernelUnlockLwMutex(&s_mutex, 1);
}

static void lyrics_load_config(void)
{
    char buf[128];
    SceUID fd;
    int got;

    s_mode = YM_LYRICS_MODE_ON;
    fd = fs_open(LYRICS_CFG_PATH, PSP_O_RDONLY, 0777);
    if (fd < 0) return;
    got = fs_read(fd, buf, sizeof(buf) - 1);
    fs_close(fd);
    if (got <= 0) return;
    buf[got] = '\0';
    if (strstr(buf, "mode=2") != NULL) {
        s_mode = YM_LYRICS_MODE_ALWAYS;
    } else if (strstr(buf, "mode=0") != NULL || strstr(buf, "enabled=0") != NULL) {
        s_mode = YM_LYRICS_MODE_OFF;
    } else if (strstr(buf, "mode=1") != NULL || strstr(buf, "enabled=1") != NULL) {
        s_mode = YM_LYRICS_MODE_ON;
    }
}

static void lyrics_save_config(void)
{
    char buf[48];
    int n = snprintf(buf, sizeof(buf), "enabled=%d\nmode=%d\n",
                     s_mode != YM_LYRICS_MODE_OFF ? 1 : 0, (int)s_mode);
    if (n > 0 && n < (int)sizeof(buf)) {
        fs_write_deferred(LYRICS_CFG_PATH, buf, (size_t)n);
    }
}

/* Strip anything unsafe from track_id for cache filenames. */
static int lyrics_build_cache_path(const char *track_id, char *out, size_t out_size)
{
    char safe[TRACK_ID_SIZE];
    size_t i = 0;
    size_t w = 0;
    int n;

    if (!track_id || !track_id[0] || !out || out_size == 0) return -1;
    while (track_id[i] && w + 1 < sizeof(safe)) {
        unsigned char c = (unsigned char)track_id[i++];
        if (isalnum(c) || c == '_' || c == '-') {
            safe[w++] = (char)c;
        }
    }
    safe[w] = '\0';
    if (w == 0) return -1;
    n = snprintf(out, out_size, "%s/%s.lrc", LYRICS_CACHE_DIR, safe);
    return (n > 0 && (size_t)n < out_size) ? 0 : -1;
}

static int cmp_lyrics_line(const void *a, const void *b)
{
    const YmLyricsLine *la = (const YmLyricsLine *)a;
    const YmLyricsLine *lb = (const YmLyricsLine *)b;
    if (la->time_ms < lb->time_ms) return -1;
    if (la->time_ms > lb->time_ms) return 1;
    if (la->off < lb->off) return -1;
    if (la->off > lb->off) return 1;
    return 0;
}

/* Parse timestamp "[mm:ss.xx]" or "[mm:ss.xxx]" or "[mm:ss]".
 * Returns pointer after ']' on match (and sets *out_ms), or NULL otherwise. */
static const char *parse_lrc_tag(const char *p, int *out_ms)
{
    int mins = 0;
    int secs = 0;
    int frac_ms = 0;
    int digits = 0;

    if (!p || p[0] != '[') return NULL;
    p++;
    if (!isdigit((unsigned char)*p)) return NULL;
    while (isdigit((unsigned char)*p) && digits < 4) {
        mins = mins * 10 + (*p - '0');
        p++;
        digits++;
    }
    if (*p != ':') return NULL;
    p++;
    digits = 0;
    while (isdigit((unsigned char)*p) && digits < 2) {
        secs = secs * 10 + (*p - '0');
        p++;
        digits++;
    }
    if (digits == 0) return NULL;
    if (*p == '.' || *p == ':') {
        int scale = 100;
        p++;
        while (isdigit((unsigned char)*p)) {
            if (scale > 0) {
                frac_ms += (*p - '0') * scale;
                scale /= 10;
            }
            p++;
        }
    }
    if (*p != ']') return NULL;
    if (out_ms) {
        *out_ms = mins * 60000 + secs * 1000 + frac_ms;
    }
    return p + 1;
}

static int is_lrc_meta_tag(const char *s, size_t len)
{
    if (len < 4 || s[0] != '[' || s[len - 1] != ']') return 0;
    if (isdigit((unsigned char)s[1])) return 0;
    return strchr(s, ':') != NULL;
}

/* Parse LRC or plain text into a YmLyricsSnapshot. Returns line count. */
static int lyrics_parse_text(const char *raw, YmLyricsSnapshot *dst)
{
    const char *p = raw;
    size_t pool_used = 0;
    int synced_hits = 0;
    int line_count = 0;

    if (!raw || !dst) return 0;
    dst->line_count = 0;
    dst->is_synced = 0;
    dst->text_pool[0] = '\0';

    /* Skip UTF-8 BOM if present. */
    if ((unsigned char)p[0] == 0xEF &&
        (unsigned char)p[1] == 0xBB &&
        (unsigned char)p[2] == 0xBF) {
        p += 3;
    }

    while (*p && line_count < YM_LYRICS_MAX_LINES) {
        const char *line_start = p;
        const char *line_end;
        size_t raw_len;
        int times[8];
        int time_cnt = 0;
        const char *text_ptr;
        size_t text_len;
        int t;

        while (*p && *p != '\n' && *p != '\r') p++;
        line_end = p;
        if (*p == '\r') p++;
        if (*p == '\n') p++;

        /* Skip our own cache header comment line. */
        raw_len = (size_t)(line_end - line_start);
        if (raw_len >= 13 && strncmp(line_start, "#LYUDSKOE_LRC", 13) == 0) {
            continue;
        }

        /* Trim leading spaces. */
        while (line_start < line_end && (*line_start == ' ' || *line_start == '\t')) {
            line_start++;
        }
        while (line_end > line_start && (line_end[-1] == ' ' || line_end[-1] == '\t')) {
            line_end--;
        }
        raw_len = (size_t)(line_end - line_start);
        if (raw_len == 0) {
            /* Keep single blank spacer only for plain lyrics. */
            if (synced_hits == 0 && line_count > 0 &&
                dst->lines[line_count - 1].len > 0 &&
                pool_used + 1 < YM_LYRICS_TEXT_POOL) {
                dst->lines[line_count].time_ms = -1;
                dst->lines[line_count].off = (unsigned short)pool_used;
                dst->lines[line_count].len = 0;
                dst->text_pool[pool_used++] = '\0';
                line_count++;
            }
            continue;
        }

        /* Extract one or more leading [mm:ss.xx] tags. */
        text_ptr = line_start;
        while (time_cnt < 8 && text_ptr < line_end && *text_ptr == '[') {
            int ms = 0;
            const char *after = parse_lrc_tag(text_ptr, &ms);
            if (!after) break;
            times[time_cnt++] = ms;
            text_ptr = after;
        }

        if (time_cnt == 0 && is_lrc_meta_tag(line_start, raw_len)) {
            continue;
        }

        while (text_ptr < line_end && (*text_ptr == ' ' || *text_ptr == '\t')) {
            text_ptr++;
        }
        text_len = (size_t)(line_end - text_ptr);

        /* Skip empty synced lines (instrumental pauses) or render as "♪" */
        if (time_cnt > 0 && text_len == 0) {
            continue;
        }

        if (text_len > 240) text_len = 240;
        if (pool_used + text_len + 1 >= YM_LYRICS_TEXT_POOL) {
            break;
        }

        {
            unsigned short off = (unsigned short)pool_used;
            size_t out_len = 0;
            size_t k = 0;
            /* Copy line text while stripping enhanced-LRC inline <mm:ss.xx> tags. */
            while (k < text_len && pool_used + 1 < YM_LYRICS_TEXT_POOL) {
                if (text_ptr[k] == '<' && k + 4 < text_len &&
                    isdigit((unsigned char)text_ptr[k + 1])) {
                    size_t end_tag = k + 1;
                    int has_colon = 0;
                    while (end_tag < text_len && text_ptr[end_tag] != '>' &&
                           (isdigit((unsigned char)text_ptr[end_tag]) ||
                            text_ptr[end_tag] == ':' || text_ptr[end_tag] == '.')) {
                        if (text_ptr[end_tag] == ':') has_colon = 1;
                        end_tag++;
                    }
                    if (has_colon && end_tag < text_len && text_ptr[end_tag] == '>') {
                        k = end_tag + 1;
                        continue;
                    }
                }
                dst->text_pool[pool_used++] = text_ptr[k++];
                out_len++;
            }
            dst->text_pool[pool_used++] = '\0';

            if (time_cnt > 0) {
                synced_hits++;
                for (t = 0; t < time_cnt && line_count < YM_LYRICS_MAX_LINES; t++) {
                    dst->lines[line_count].time_ms = times[t];
                    dst->lines[line_count].off = off;
                    dst->lines[line_count].len = (unsigned short)out_len;
                    line_count++;
                }
            } else {
                dst->lines[line_count].time_ms = -1;
                dst->lines[line_count].off = off;
                dst->lines[line_count].len = (unsigned short)out_len;
                line_count++;
            }
        }
    }

    if (synced_hits >= 2) {
        /* Keep only synced lines if mixed, then sort by timestamp. */
        int w = 0;
        int r;
        for (r = 0; r < line_count; r++) {
            if (dst->lines[r].time_ms >= 0) {
                dst->lines[w++] = dst->lines[r];
            }
        }
        line_count = w;
        qsort(dst->lines, (size_t)line_count, sizeof(YmLyricsLine), cmp_lyrics_line);
        dst->is_synced = 1;
    } else {
        dst->is_synced = 0;
    }
    dst->line_count = line_count;
    return line_count;
}

static int lyrics_read_cache(const char *track_id, char *out_buf, size_t out_size,
                             char *out_src, size_t out_src_size, int *out_v2)
{
    char path[128];
    SceUID fd;
    int got;

    if (out_v2) *out_v2 = 0;
    if (lyrics_build_cache_path(track_id, path, sizeof(path)) != 0) return -1;
    fd = fs_open(path, PSP_O_RDONLY, 0777);
    if (fd < 0) return -1;
    got = fs_read(fd, out_buf, out_size - 1);
    fs_close(fd);
    if (got <= 0) return -1;
    out_buf[got] = '\0';

    if (out_src && out_src_size > 0) {
        snprintf(out_src, out_src_size, "cache");
        if (strncmp(out_buf, "#LYUDSKOE_LRC src=", 18) == 0) {
            const char *s = out_buf + 18;
            const char *eol = strchr(out_buf, '\n');
            size_t k = 0;
            while (s[k] && s[k] != ' ' && s[k] != '\r' && s[k] != '\n' &&
                   k + 1 < out_src_size) {
                out_src[k] = s[k];
                k++;
            }
            if (k > 0) out_src[k] = '\0';
            if (out_v2 && eol) {
                const char *vp = strstr(out_buf, " v=3");
                if (vp && vp < eol) *out_v2 = 1;
            }
        }
    }
    return got;
}

static void lyrics_write_cache(const char *track_id, const char *src_name,
                               int is_synced, int mark_clean_v3, const char *raw_text)
{
    char path[128];
    char hdr[64];
    int hlen;
    size_t rlen;
    char *combined;

    if (!raw_text || !raw_text[0]) return;
    if (lyrics_build_cache_path(track_id, path, sizeof(path)) != 0) return;
    if (fs_ensure_dir(path) != 0) return;

    hlen = snprintf(hdr, sizeof(hdr),
                    mark_clean_v3 ? "#LYUDSKOE_LRC src=%s sync=%d v=3\n"
                                  : "#LYUDSKOE_LRC src=%s sync=%d\n",
                    src_name ? src_name : "web", is_synced ? 1 : 0);
    if (hlen <= 0) return;
    rlen = strlen(raw_text);
    if (rlen > LYRICS_RAW_MAX - 64) rlen = LYRICS_RAW_MAX - 64;

    combined = (char *)malloc((size_t)hlen + rlen);
    if (!combined) return;
    memcpy(combined, hdr, (size_t)hlen);
    memcpy(combined + hlen, raw_text, rlen);
    fs_write_atomic(path, combined, (size_t)hlen + rlen);
    free(combined);
}

/* Trim leading/trailing ASCII whitespace in place. */
static void lyrics_trim_inplace(char *s)
{
    size_t len;
    char *start;
    if (!s || !s[0]) return;
    start = s;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n') start++;
    if (start != s) memmove(s, start, strlen(start) + 1);
    len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                       s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = '\0';
    }
}

/* Heuristic detector for censored lyrics:
 *  - Asterisk masks ("**", "***", "****")
 *  - LRCLIB/Musixmatch dash-censorship ("17 - ударов", "моя -", "столовый -,") >= 2 times. */
static int lyrics_looks_censored(const char *raw)
{
    const char *p = raw;
    int dash_masks = 0;

    if (!raw || !raw[0]) return 0;
    if (strncmp(p, "#LYUDSKOE_LRC", 13) == 0) {
        const char *nl = strchr(p, '\n');
        if (nl) p = nl + 1;
    }

    while (*p) {
        if (p[0] == '*' && p[1] == '*') {
            return 1;
        }
        /* Standalone ASCII hyphen after space: " - ", " -,", " -.", " -\n", " -\0". */
        if (p[0] == ' ' && p[1] == '-') {
            char next = p[2];
            if (next == ' ' || next == ',' || next == '.' || next == '!' ||
                next == '?' || next == '\r' || next == '\n' || next == '\0') {
                dash_masks++;
                if (dash_masks >= 2) return 1;
            }
        }
        p++;
    }
    return 0;
}

static int lyrics_has_lrc_timestamps(const char *raw)
{
    const char *p = raw;
    int hits = 0;
    if (!raw) return 0;
    while (*p) {
        if (*p == '[' && parse_lrc_tag(p, NULL) != NULL) {
            hits++;
            if (hits >= 2) return 1;
        }
        p++;
    }
    return 0;
}

static void lyrics_utf16_to_utf8(const unsigned char *in, size_t in_len, int be,
                                 char *out, size_t out_sz)
{
    size_t i = 0;
    size_t w = 0;
    if (!in || !out || out_sz == 0) return;
    if (in_len >= 2) {
        if (in[0] == 0xFF && in[1] == 0xFE) { be = 0; i = 2; }
        else if (in[0] == 0xFE && in[1] == 0xFF) { be = 1; i = 2; }
    }
    while (i + 1 < in_len && w + 4 < out_sz) {
        unsigned int cp = be ? (((unsigned int)in[i] << 8) | in[i + 1])
                             : ((unsigned int)in[i] | ((unsigned int)in[i + 1] << 8));
        i += 2;
        if (cp == 0) break;
        if (cp < 0x80) {
            out[w++] = (char)cp;
        } else if (cp < 0x800) {
            out[w++] = (char)(0xC0 | (cp >> 6));
            out[w++] = (char)(0x80 | (cp & 0x3F));
        } else {
            out[w++] = (char)(0xE0 | (cp >> 12));
            out[w++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[w++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    out[w] = '\0';
}

/* Read TITLE / ARTIST from FLAC VORBIS_COMMENT or MP3 ID3v2 tags of an uncensored file.
 * Fast (~1 ms): skips embedded PICTURE/APIC frames via fs_lseek. */
static int lyrics_extract_tags_from_file(const char *path,
                                         char *out_title, size_t title_sz,
                                         char *out_artist, size_t artist_sz)
{
    SceUID fd;
    unsigned char hdr[10];

    if (out_title && title_sz > 0) out_title[0] = '\0';
    if (out_artist && artist_sz > 0) out_artist[0] = '\0';
    if (!path || !path[0]) return 0;

    fd = fs_open(path, PSP_O_RDONLY, 0777);
    if (fd < 0) return 0;
    if (fs_read(fd, hdr, 10) < 10) {
        fs_close(fd);
        return 0;
    }

    if (memcmp(hdr, "fLaC", 4) == 0) {
        /* Walk FLAC metadata blocks; VORBIS_COMMENT is block type 4. */
        int blk;
        if (fs_lseek(fd, 4, PSP_SEEK_SET) != 4) {
            fs_close(fd);
            return 0;
        }
        for (blk = 0; blk < 16; blk++) {
            unsigned char bh[4];
            int is_last, btype;
            unsigned int blen;
            if (fs_read(fd, bh, 4) != 4) break;
            is_last = (bh[0] & 0x80) != 0;
            btype = bh[0] & 0x7F;
            blen = ((unsigned int)bh[1] << 16) | ((unsigned int)bh[2] << 8) | bh[3];
            if (btype == 4 && blen >= 8 && blen <= 8192) {
                unsigned char *buf = (unsigned char *)malloc(blen);
                if (buf) {
                    if (fs_read(fd, buf, blen) == (int)blen) {
                        unsigned int vlen = (unsigned int)buf[0] | ((unsigned int)buf[1] << 8) |
                                            ((unsigned int)buf[2] << 16) | ((unsigned int)buf[3] << 24);
                        size_t pos = 4 + (size_t)vlen;
                        if (pos + 4 <= blen) {
                            unsigned int cnt = (unsigned int)buf[pos] | ((unsigned int)buf[pos + 1] << 8) |
                                               ((unsigned int)buf[pos + 2] << 16) | ((unsigned int)buf[pos + 3] << 24);
                            unsigned int c;
                            pos += 4;
                            for (c = 0; c < cnt && c < 64 && pos + 4 <= blen; c++) {
                                unsigned int clen = (unsigned int)buf[pos] | ((unsigned int)buf[pos + 1] << 8) |
                                                    ((unsigned int)buf[pos + 2] << 16) | ((unsigned int)buf[pos + 3] << 24);
                                pos += 4;
                                if (pos + clen > blen) break;
                                if (out_title && !out_title[0] && clen > 6 &&
                                    strncasecmp((const char *)(buf + pos), "TITLE=", 6) == 0) {
                                    size_t n = clen - 6;
                                    if (n >= title_sz) n = title_sz - 1;
                                    memcpy(out_title, buf + pos + 6, n);
                                    out_title[n] = '\0';
                                    lyrics_trim_inplace(out_title);
                                } else if (out_artist && !out_artist[0] && clen > 7 &&
                                           strncasecmp((const char *)(buf + pos), "ARTIST=", 7) == 0) {
                                    size_t n = clen - 7;
                                    if (n >= artist_sz) n = artist_sz - 1;
                                    memcpy(out_artist, buf + pos + 7, n);
                                    out_artist[n] = '\0';
                                    lyrics_trim_inplace(out_artist);
                                }
                                pos += clen;
                            }
                        }
                    }
                    free(buf);
                }
                break;
            }
            if (is_last) break;
            if (fs_lseek(fd, (SceOff)blen, PSP_SEEK_CUR) < 0) break;
        }
    } else if (memcmp(hdr, "ID3", 3) == 0 && (hdr[3] == 3 || hdr[3] == 4)) {
        /* Walk ID3v2.3 / ID3v2.4 frames for TIT2 / TPE1. */
        int v4 = (hdr[3] == 4);
        unsigned int tag_sz = (((unsigned int)(hdr[6] & 0x7F)) << 21) |
                              (((unsigned int)(hdr[7] & 0x7F)) << 14) |
                              (((unsigned int)(hdr[8] & 0x7F)) << 7)  |
                              ((unsigned int)(hdr[9] & 0x7F));
        unsigned int pos = 10;
        unsigned int end = 10 + tag_sz;
        int frames = 0;
        if (end > 2 * 1024 * 1024) end = 2 * 1024 * 1024;
        while (pos + 10 <= end && frames < 64) {
            unsigned char fh[10];
            unsigned int fsz;
            frames++;
            if (fs_read(fd, fh, 10) != 10) break;
            if (fh[0] == 0) break;
            if (v4) {
                fsz = (((unsigned int)(fh[4] & 0x7F)) << 21) |
                      (((unsigned int)(fh[5] & 0x7F)) << 14) |
                      (((unsigned int)(fh[6] & 0x7F)) << 7)  |
                      ((unsigned int)(fh[7] & 0x7F));
            } else {
                fsz = ((unsigned int)fh[4] << 24) | ((unsigned int)fh[5] << 16) |
                      ((unsigned int)fh[6] << 8)  | (unsigned int)fh[7];
            }
            pos += 10;
            if (fsz == 0 || pos + fsz > end) break;
            if ((memcmp(fh, "TIT2", 4) == 0 || memcmp(fh, "TPE1", 4) == 0) &&
                fsz >= 2 && fsz <= 512) {
                unsigned char fbuf[512];
                if (fs_read(fd, fbuf, fsz) == (int)fsz) {
                    char *dst = (memcmp(fh, "TIT2", 4) == 0) ? out_title : out_artist;
                    size_t dst_sz = (memcmp(fh, "TIT2", 4) == 0) ? title_sz : artist_sz;
                    if (dst && dst_sz > 1 && !dst[0]) {
                        unsigned char enc = fbuf[0];
                        if (enc == 0 || enc == 3) {
                            size_t n = fsz - 1;
                            if (n >= dst_sz) n = dst_sz - 1;
                            memcpy(dst, fbuf + 1, n);
                            dst[n] = '\0';
                        } else if (enc == 1 || enc == 2) {
                            lyrics_utf16_to_utf8(fbuf + 1, fsz - 1, enc == 2, dst, dst_sz);
                        }
                        lyrics_trim_inplace(dst);
                    }
                }
            } else {
                if (fs_lseek(fd, (SceOff)fsz, PSP_SEEK_CUR) < 0) break;
            }
            pos += fsz;
            if (out_title && out_title[0] && out_artist && out_artist[0]) break;
        }
    }

    fs_close(fd);
    return (out_title && out_title[0]) ? 1 : 0;
}

static int lyrics_read_uncensored_audio_tags(const char *track_id,
                                             char *out_title, size_t title_sz,
                                             char *out_artist, size_t artist_sz)
{
    AudioCacheStatus ac;
    int tries;
    char cand[128];

    if (out_title && title_sz > 0) out_title[0] = '\0';
    if (out_artist && artist_sz > 0) out_artist[0] = '\0';
    if (!track_id || !track_id[0]) return 0;

    /* 1) Check common uncensored cache filenames on disk immediately (instant). */
    {
        static const char *const kSuffixes[] = {
            "u.lossless.flac", "u.lossless.flac.part",
            "u.hq.mp3", "u.hq.mp3.part",
            "u.hq.flac", "u.hq.flac.part"
        };
        size_t i;
        for (i = 0; i < sizeof(kSuffixes) / sizeof(kSuffixes[0]); i++) {
            snprintf(cand, sizeof(cand), "cache_music/%s.%s", track_id, kSuffixes[i]);
            if (lyrics_extract_tags_from_file(cand, out_title, title_sz,
                                              out_artist, artist_sz)) {
                return 1;
            }
        }
    }

    /* 2) If the uncensored audio file is currently starting download, wait briefly
     * up to 5s for the first 4 KB (FLAC VORBIS_COMMENT / MP3 ID3v2 header) so we can
     * read its original uncensored TITLE tag (e.g. "17" -> "семнадцать ножевых"). */
    for (tries = 0; tries < 50 && !s_cancel && !s_shutdown; tries++) {
        memset(&ac, 0, sizeof(ac));
        audio_cache_get_status(&ac);
        if (strcmp(ac.track_id, track_id) == 0 && ac.path[0] &&
            (ac.downloaded_bytes >= 4096 || ac.complete)) {
            if (lyrics_extract_tags_from_file(ac.path, out_title, title_sz,
                                              out_artist, artist_sz)) {
                return 1;
            }
            break;
        }
        if (ac.track_id[0] && strcmp(ac.track_id, track_id) != 0) {
            break;
        }
        if (ac.state == AUDIO_CACHE_ERROR ||
            ac.state == AUDIO_CACHE_CANCELLED) {
            break;
        }
        sceKernelDelayThread(100 * 1000);
    }
    return 0;
}

/* Fetch synced/plain lyrics from Yandex Music /tracks/{id}/lyrics. */
static int lyrics_fetch_yandex(const char *track_id, const char *token,
                               char *out_buf, size_t out_size)
{
    const mbedtls_md_info_t *md_info;
    time_t now;
    char ts[24];
    char sign_in[96];
    unsigned char digest[32];
    unsigned char b64_raw[64];
    char b64[64];
    size_t olen = 0;
    char *sign_enc;
    char url[512];
    NetHttpResponse resp;
    cJSON *root = NULL;
    cJSON *res = NULL;
    cJSON *dl_url = NULL;
    char lrc_url[512];
    int fmt_idx;
    static const char *const kFormats[2] = { "LRC", "TEXT" };

    if (!track_id || !track_id[0] || !token || !token[0]) return -1;
    now = time(NULL);
    if (now <= 0) return -1;
    snprintf(ts, sizeof(ts), "%ld", (long)now);
    snprintf(sign_in, sizeof(sign_in), "%s%s", track_id, ts);

    md_info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md_info ||
        mbedtls_md_hmac(md_info,
                        (const unsigned char *)LYRICS_HMAC_SECRET,
                        strlen(LYRICS_HMAC_SECRET),
                        (const unsigned char *)sign_in,
                        strlen(sign_in),
                        digest) != 0) {
        return -1;
    }
    if (mbedtls_base64_encode(b64_raw, sizeof(b64_raw), &olen,
                              digest, sizeof(digest)) != 0 ||
        olen >= sizeof(b64)) {
        return -1;
    }
    memcpy(b64, b64_raw, olen);
    b64[olen] = '\0';

    sign_enc = curl_easy_escape(NULL, b64, 0);
    if (!sign_enc) return -1;

    for (fmt_idx = 0; fmt_idx < 2 && !s_cancel; fmt_idx++) {
        int ulen = snprintf(url, sizeof(url),
                            "https://api.music.yandex.net/tracks/%s/lyrics"
                            "?format=%s&timeStamp=%s&sign=%s",
                            track_id, kFormats[fmt_idx], ts, sign_enc);
        if (ulen <= 0 || (size_t)ulen >= sizeof(url)) continue;

        memset(&resp, 0, sizeof(resp));
        if (http_request(&(HttpRequest){
                .method = HTTP_GET,
                .url = url,
                .token = token,
                .client_header = LYRICS_ANDROID_CLIENT,
                .initial_buffer = HTTP_TLS_BUFFER_SMALL,
            }, &resp) != 0) {
            net_http_response_free(&resp);
            continue;
        }
        if (resp.status_code != 200 || !resp.body || resp.body_size <= 0) {
            net_http_response_free(&resp);
            continue;
        }
        root = ym_json_parse_len(resp.body, (size_t)resp.body_size, NULL);
        net_http_response_free(&resp);
        if (!root) continue;

        res = cJSON_GetObjectItemCaseSensitive(root, "result");
        dl_url = cJSON_IsObject(res)
                     ? cJSON_GetObjectItemCaseSensitive(res, "downloadUrl")
                     : NULL;
        lrc_url[0] = '\0';
        if (cJSON_IsString(dl_url) && dl_url->valuestring &&
            strncmp(dl_url->valuestring, "http", 4) == 0) {
            snprintf(lrc_url, sizeof(lrc_url), "%s", dl_url->valuestring);
        }
        cJSON_Delete(root);
        root = NULL;

        if (!lrc_url[0]) continue;

        memset(&resp, 0, sizeof(resp));
        if (http_request(&(HttpRequest){
                .method = HTTP_GET,
                .url = lrc_url,
                .no_client_header = 1,
                .user_agent = LYRICS_UA,
                .initial_buffer = HTTP_TLS_BUFFER_SMALL,
            }, &resp) == 0 &&
            resp.status_code == 200 && resp.body && resp.body_size > 0) {
            size_t copy = (size_t)resp.body_size;
            if (copy >= out_size) copy = out_size - 1;
            memcpy(out_buf, resp.body, copy);
            out_buf[copy] = '\0';
            net_http_response_free(&resp);
            curl_free(sign_enc);
            logLine("lyrics: yandex ok track='%s' fmt=%s bytes=%u\n",
                    track_id, kFormats[fmt_idx], (unsigned)copy);
            return (int)copy;
        }
        net_http_response_free(&resp);
    }

    curl_free(sign_enc);
    return -1;
}

/* Extract syncedLyrics (preferred) or plainLyrics from a single LRCLIB object. */
static int lrclib_extract_obj(const cJSON *obj, char *out_buf, size_t out_size)
{
    const cJSON *synced;
    const cJSON *plain;
    const char *chosen = NULL;
    size_t len;

    if (!cJSON_IsObject(obj)) return -1;
    synced = cJSON_GetObjectItemCaseSensitive(obj, "syncedLyrics");
    plain = cJSON_GetObjectItemCaseSensitive(obj, "plainLyrics");
    if (cJSON_IsString(synced) && synced->valuestring && synced->valuestring[0]) {
        chosen = synced->valuestring;
    } else if (cJSON_IsString(plain) && plain->valuestring && plain->valuestring[0]) {
        chosen = plain->valuestring;
    }
    if (!chosen) return -1;
    len = strlen(chosen);
    if (len >= out_size) len = out_size - 1;
    memcpy(out_buf, chosen, len);
    out_buf[len] = '\0';
    return (int)len;
}

/* Score a single LRCLIB JSON object (higher = better; <0 = reject). */
static int lrclib_score_obj(const cJSON *obj, int target_dur_s,
                            const char *must_contain_word,
                            char *tmp_buf, size_t tmp_sz, int *out_len)
{
    const cJSON *synced;
    const cJSON *plain;
    const cJSON *dur_node;
    int is_synced = 0;
    int len;
    int score = 0;

    if (!cJSON_IsObject(obj)) return -1;
    synced = cJSON_GetObjectItemCaseSensitive(obj, "syncedLyrics");
    plain = cJSON_GetObjectItemCaseSensitive(obj, "plainLyrics");
    if (cJSON_IsString(synced) && synced->valuestring && synced->valuestring[0]) {
        is_synced = 1;
    } else if (!(cJSON_IsString(plain) && plain->valuestring && plain->valuestring[0])) {
        return -1;
    }

    dur_node = cJSON_GetObjectItemCaseSensitive(obj, "duration");
    if (target_dur_s > 0 && cJSON_IsNumber(dur_node) && dur_node->valuedouble > 1.0) {
        int idur = (int)(dur_node->valuedouble + 0.5);
        int diff = idur - target_dur_s;
        if (diff < 0) diff = -diff;
        if (diff > 15) return -1;
        score += (diff <= 20) ? (20 - diff) : 0;
    }

    len = lrclib_extract_obj(obj, tmp_buf, tmp_sz);
    if (len <= 0) return -1;

    if (must_contain_word && must_contain_word[0] &&
        strstr(tmp_buf, must_contain_word) == NULL) {
        return -1;
    }

    if (!lyrics_looks_censored(tmp_buf)) score += 100;
    if (is_synced) score += 30;
    if (out_len) *out_len = len;
    return score;
}

static void lrclib_primary_artist(const char *artist, char *out, size_t out_sz)
{
    const char *comma;
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!artist || !artist[0]) return;
    comma = strchr(artist, ',');
    if (comma && (size_t)(comma - artist) < out_sz) {
        size_t alen = (size_t)(comma - artist);
        memcpy(out, artist, alen);
        out[alen] = '\0';
    } else {
        snprintf(out, out_sz, "%s", artist);
    }
    lyrics_trim_inplace(out);
}

/* Query an LRCLIB search endpoint returning a JSON array and pick best scored item. */
static int lrclib_query_array(const char *url, int target_dur_s,
                              const char *must_contain_word,
                              char *best_buf, size_t best_sz,
                              int *io_best_score, int *io_best_len)
{
    NetHttpResponse resp;
    cJSON *root;
    char *tmp;
    int updated = 0;

    if (!url || !best_buf || !io_best_score || !io_best_len) return 0;
    tmp = (char *)malloc(best_sz);
    if (!tmp) return 0;

    memset(&resp, 0, sizeof(resp));
    if (http_request(&(HttpRequest){
            .method = HTTP_GET,
            .url = url,
            .no_client_header = 1,
            .accept_gzip = 1,
            .user_agent = LYRICS_UA,
            .initial_buffer = HTTP_TLS_BUFFER_SMALL,
        }, &resp) == 0 &&
        resp.status_code == 200 && resp.body && resp.body_size > 0) {
        root = ym_json_parse_len(resp.body, (size_t)resp.body_size, NULL);
        if (cJSON_IsArray(root)) {
            int n = cJSON_GetArraySize(root);
            int i;
            for (i = 0; i < n && i < 15; i++) {
                int len = 0;
                int sc = lrclib_score_obj(cJSON_GetArrayItem(root, i),
                                          target_dur_s, must_contain_word,
                                          tmp, best_sz, &len);
                if (sc > *io_best_score) {
                    memcpy(best_buf, tmp, (size_t)len + 1);
                    *io_best_score = sc;
                    *io_best_len = len;
                    updated = 1;
                }
            }
        }
        if (root) cJSON_Delete(root);
    }
    net_http_response_free(&resp);
    free(tmp);
    return updated;
}

/* Fetch uncensored synced/plain lyrics from LRCLIB:
 *  1) /api/get (exact match with duration)
 *  2) /api/search?artist_name=...&track_name=... (picks uncensored + synced + closest duration)
 *  3) /api/search?q=<artist> <title> (only if nothing found yet). */
static int lyrics_fetch_lrclib(const char *artist, const char *title,
                               int duration_ms, char *out_buf, size_t out_size)
{
    char primary_artist[128];
    char *enc_art = NULL;
    char *enc_tit = NULL;
    char url[768];
    NetHttpResponse resp;
    cJSON *root = NULL;
    int dur_s = duration_ms > 0 ? (duration_ms + 500) / 1000 : 0;
    int best_score = -1;
    int best_len = -1;

    if (!title || !title[0] || !out_buf || out_size < 16) return -1;
    lrclib_primary_artist(artist, primary_artist, sizeof(primary_artist));

    if (primary_artist[0] && !s_cancel) {
        enc_art = curl_easy_escape(NULL, primary_artist, 0);
        enc_tit = curl_easy_escape(NULL, title, 0);
        if (enc_art && enc_tit) {
            /* 1) Exact match via /api/get (gzipped ~1-3 KB: fast & avoids Cloudflare 16KB throttling!) */
            for (int try_nodur = 0; try_nodur < (dur_s > 0 ? 2 : 1) && !s_cancel; try_nodur++) {
                if (dur_s > 0 && try_nodur == 0) {
                    snprintf(url, sizeof(url),
                             "https://lrclib.net/api/get?artist_name=%s&track_name=%s&duration=%d",
                             enc_art, enc_tit, dur_s);
                } else {
                    snprintf(url, sizeof(url),
                             "https://lrclib.net/api/get?artist_name=%s&track_name=%s",
                             enc_art, enc_tit);
                }
                memset(&resp, 0, sizeof(resp));
                if (http_request(&(HttpRequest){
                        .method = HTTP_GET,
                        .url = url,
                        .no_client_header = 1,
                        .accept_gzip = 1,
                        .user_agent = LYRICS_UA,
                        .initial_buffer = HTTP_TLS_BUFFER_SMALL,
                    }, &resp) == 0 &&
                    resp.status_code == 200 && resp.body && resp.body_size > 0) {
                    root = ym_json_parse_len(resp.body, (size_t)resp.body_size, NULL);
                    if (root) {
                        int len = 0;
                        int sc = lrclib_score_obj(root, dur_s, NULL, out_buf, out_size, &len);
                        if (sc > best_score) {
                            best_score = sc;
                            best_len = len;
                        }
                        cJSON_Delete(root);
                        root = NULL;
                    }
                }
                net_http_response_free(&resp);
                if (best_len > 0) break;
            }

            /* Fast exit if we already have an uncensored synced match! */
            if (best_score >= 130 && best_len > 0) {
                curl_free(enc_art);
                curl_free(enc_tit);
                logLine("lyrics: lrclib /api/get uncensored sync ok bytes=%d\n", best_len);
                return best_len;
            }

            /* 2) Structured search (avoids wrong-track hijacks like "CUPSIZE 17" -> "17 SEVENTEEN"). */
            if (!s_cancel) {
                snprintf(url, sizeof(url),
                         "https://lrclib.net/api/search?artist_name=%s&track_name=%s",
                         enc_art, enc_tit);
                lrclib_query_array(url, dur_s, NULL, out_buf, out_size,
                                   &best_score, &best_len);
            }
        }
        if (enc_art) curl_free(enc_art);
        if (enc_tit) curl_free(enc_tit);
        if (best_len > 0) {
            logLine("lyrics: lrclib matched title='%.32s' score=%d bytes=%d\n",
                    title, best_score, best_len);
            return best_len;
        }
    }

    /* 3) Broad fuzzy search only if structured search returned nothing. */
    if (!s_cancel) {
        char qbuf[256];
        char *enc_q;
        if (primary_artist[0]) {
            snprintf(qbuf, sizeof(qbuf), "%s %s", primary_artist, title);
        } else {
            snprintf(qbuf, sizeof(qbuf), "%s", title);
        }
        enc_q = curl_easy_escape(NULL, qbuf, 0);
        if (enc_q) {
            snprintf(url, sizeof(url), "https://lrclib.net/api/search?q=%s", enc_q);
            curl_free(enc_q);
            lrclib_query_array(url, dur_s, NULL, out_buf, out_size,
                               &best_score, &best_len);
        }
        if (best_len > 0) {
            logLine("lyrics: lrclib /api/search ok score=%d bytes=%d\n",
                    best_score, best_len);
            return best_len;
        }
    }

    return -1;
}

/* Last-resort uncensored lookup for renamed tracks without audio TITLE tags:
 * extract two distinctive words from the censored lyrics (e.g. "семнадцать" + "живот")
 * and search LRCLIB by "<artist> <word1>" while verifying <word2> + duration match. */
static int lyrics_fetch_lrclib_by_snippet(const char *artist, const char *censored_raw,
                                          int duration_ms, char *out_buf, size_t out_size)
{
    char primary_artist[128];
    char words[4][48];
    int word_cnt = 0;
    const char *p = censored_raw;
    int dur_s = duration_ms > 0 ? (duration_ms + 500) / 1000 : 0;
    int i;

    if (!artist || !artist[0] || !censored_raw || !censored_raw[0]) return -1;
    lrclib_primary_artist(artist, primary_artist, sizeof(primary_artist));
    if (!primary_artist[0]) return -1;

    if (strncmp(p, "#LYUDSKOE_LRC", 13) == 0) {
        const char *nl = strchr(p, '\n');
        if (nl) p = nl + 1;
    }

    while (*p && word_cnt < 4) {
        while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' ||
                      *p == ',' || *p == '.' || *p == '!' || *p == '?' ||
                      *p == '-' || *p == '"' || *p == '\'' || *p == '(' || *p == ')')) {
            p++;
        }
        if (*p == '[') {
            while (*p && *p != ']') p++;
            if (*p == ']') p++;
            continue;
        }
        if (!*p) break;
        {
            const char *start = p;
            int utf8_chars = 0;
            int has_star = 0;
            while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' &&
                   *p != ',' && *p != '.' && *p != '!' && *p != '?' && *p != '[') {
                unsigned char ch = (unsigned char)*p;
                if (ch == '*') has_star = 1;
                if ((ch & 0xC0) != 0x80) utf8_chars++;
                p++;
            }
            if (!has_star && utf8_chars >= 6) {
                size_t blen = (size_t)(p - start);
                if (blen < sizeof(words[0])) {
                    int dup = 0;
                    for (i = 0; i < word_cnt; i++) {
                        if (strlen(words[i]) == blen && memcmp(words[i], start, blen) == 0) {
                            dup = 1;
                            break;
                        }
                    }
                    if (!dup) {
                        memcpy(words[word_cnt], start, blen);
                        words[word_cnt][blen] = '\0';
                        word_cnt++;
                    }
                }
            }
        }
    }

    if (word_cnt < 2) return -1;

    for (i = 0; i < word_cnt && i < 3 && !s_cancel; i++) {
        const char *verify_word = words[(i + 1) % word_cnt];
        char qbuf[256];
        char url[768];
        char *enc_q;
        int best_score = 99; /* Require uncensored match (>= 100)! */
        int best_len = -1;

        snprintf(qbuf, sizeof(qbuf), "%s %s", primary_artist, words[i]);
        enc_q = curl_easy_escape(NULL, qbuf, 0);
        if (!enc_q) continue;
        snprintf(url, sizeof(url), "https://lrclib.net/api/search?q=%s", enc_q);
        curl_free(enc_q);

        if (lrclib_query_array(url, dur_s, verify_word, out_buf, out_size,
                               &best_score, &best_len) && best_len > 0) {
            logLine("lyrics: lrclib snippet recovery ok word='%s' score=%d bytes=%d\n",
                    words[i], best_score, best_len);
            return best_len;
        }
    }
    return -1;
}

static int lyrics_worker(SceSize args, void *argp)
{
    char track_id[TRACK_ID_SIZE];
    char title[256];
    char artist[256];
    int duration_ms;
    int my_gen;
    char token[256];
    char *raw = NULL;
    char *alt = NULL;
    YmLyricsSnapshot *parsed = NULL;
    char source[16];
    int got = -1;
    int from_cache = 0;
    int cache_v2 = 0;
    int had_stale_cache = 0;
    int prefer_lrclib;

    (void)args;
    (void)argp;

    lyrics_lock();
    snprintf(track_id, sizeof(track_id), "%s", s_req_track_id);
    snprintf(title, sizeof(title), "%s", s_req_title);
    snprintf(artist, sizeof(artist), "%s", s_req_artist);
    duration_ms = s_req_duration_ms;
    my_gen = s_req_gen;
    lyrics_unlock();

    net_tls_cancel_bind(&s_cancel);
    source[0] = '\0';

    raw = (char *)malloc(LYRICS_RAW_MAX);
    parsed = (YmLyricsSnapshot *)malloc(sizeof(YmLyricsSnapshot));
    if (!raw || !parsed) {
        free(raw);
        free(parsed);
        net_tls_cancel_unbind();
        lyrics_lock();
        if (s_active_gen == my_gen) s_snap.status = YM_LYRICS_ERROR;
        lyrics_unlock();
        return 0;
    }

    prefer_lrclib = ym_uncensored_enabled() && ym_uncensored_has_track(track_id);

    /* 1) Check Memory Stick cache first (instant & offline). */
    got = lyrics_read_cache(track_id, raw, LYRICS_RAW_MAX, source, sizeof(source), &cache_v2);
    if (got > 0) {
        /* Upgrade stale censored caches (e.g. cached Yandex or dash-censored LRCLIB). */
        int stale_censored = (!cache_v2 && (prefer_lrclib && strcmp(source, "yandex") == 0)) ||
                             (!cache_v2 && lyrics_looks_censored(raw));
        if (stale_censored) {
            logLine("lyrics: stale censored cache track='%s' src='%s' -> refreshing uncensored\n",
                    track_id, source);
            had_stale_cache = 1;
            got = -1;
            source[0] = '\0';
        } else {
            from_cache = 1;
            logLine("lyrics: cache hit track='%s' src='%s' bytes=%d\n",
                    track_id, source, got);
        }
    }

    /* 2) Fetch online if not cached (or upgrading stale censored cache). */
    if (got <= 0 && !s_cancel && !s_shutdown) {
        int have_token = (token_loader_read(token, sizeof(token)) == 0);
        int is_clean = 0;

        if (prefer_lrclib) {
            char tag_title[160];
            char tag_artist[160];

            /* 2a) Check original uncensored audio file tags (e.g. "17" -> "семнадцать ножевых")! */
            if (lyrics_read_uncensored_audio_tags(track_id,
                                                  tag_title, sizeof(tag_title),
                                                  tag_artist, sizeof(tag_artist)) &&
                tag_title[0] && strcasecmp(tag_title, title) != 0) {
                logLine("lyrics: audio tag title override track='%s' '%s' -> '%s'\n",
                        track_id, title, tag_title);
                got = lyrics_fetch_lrclib(tag_artist[0] ? tag_artist : artist,
                                          tag_title, duration_ms, raw, LYRICS_RAW_MAX);
                if (got > 0) {
                    snprintf(source, sizeof(source), "lrclib");
                    is_clean = !lyrics_looks_censored(raw);
                }
            }

            /* 2b) Try LRCLIB with Yandex metadata if tag lookup didn't yield clean lyrics. */
            if (!is_clean && !s_cancel) {
                alt = (char *)malloc(LYRICS_RAW_MAX);
                if (alt) {
                    int alt_got = lyrics_fetch_lrclib(artist, title, duration_ms,
                                                      alt, LYRICS_RAW_MAX);
                    if (alt_got > 0 &&
                        (got <= 0 || (!lyrics_looks_censored(alt) && lyrics_looks_censored(raw)))) {
                        memcpy(raw, alt, (size_t)alt_got + 1);
                        got = alt_got;
                        snprintf(source, sizeof(source), "lrclib");
                        is_clean = !lyrics_looks_censored(raw);
                    }
                    free(alt);
                    alt = NULL;
                }
            }

            /* 2c) If still missing, fetch Yandex as baseline (also gives clean lines for snippet recovery). */
            if (got <= 0 && !s_cancel && have_token) {
                got = lyrics_fetch_yandex(track_id, token, raw, LYRICS_RAW_MAX);
                if (got > 0) snprintf(source, sizeof(source), "yandex");
            }

            /* 2d) If result is still censored (or from Yandex on an uncensored track), try lyric-snippet recovery! */
            if (got > 0 && (!is_clean || strcmp(source, "yandex") == 0) && !s_cancel) {
                alt = (char *)malloc(LYRICS_RAW_MAX);
                if (alt) {
                    int alt_got = lyrics_fetch_lrclib_by_snippet(artist, raw, duration_ms,
                                                                 alt, LYRICS_RAW_MAX);
                    if (alt_got > 0 && !lyrics_looks_censored(alt)) {
                        memcpy(raw, alt, (size_t)alt_got + 1);
                        got = alt_got;
                        snprintf(source, sizeof(source), "lrclib");
                    }
                    free(alt);
                    alt = NULL;
                }
            }
        } else {
            if (have_token) {
                got = lyrics_fetch_yandex(track_id, token, raw, LYRICS_RAW_MAX);
                if (got > 0) snprintf(source, sizeof(source), "yandex");
            }
            /* Even for tracks not in uncensored_db, upgrade if Yandex failed or masked words! */
            if ((got <= 0 || lyrics_looks_censored(raw)) && !s_cancel) {
                alt = (char *)malloc(LYRICS_RAW_MAX);
                if (alt) {
                    int alt_got = lyrics_fetch_lrclib(artist, title, duration_ms,
                                                      alt, LYRICS_RAW_MAX);
                    if (alt_got > 0 &&
                        (got <= 0 || (!lyrics_looks_censored(alt) &&
                                      (lyrics_has_lrc_timestamps(alt) || !lyrics_has_lrc_timestamps(raw))))) {
                        memcpy(raw, alt, (size_t)alt_got + 1);
                        got = alt_got;
                        snprintf(source, sizeof(source), "lrclib");
                    }
                    free(alt);
                    alt = NULL;
                }
            }
        }
        memset(token, 0, sizeof(token));
        /* If offline/network failed while upgrading a stale cache, fall back to cached text. */
        if (got <= 0 && had_stale_cache && !s_cancel && !s_shutdown) {
            got = lyrics_read_cache(track_id, raw, LYRICS_RAW_MAX, source, sizeof(source), NULL);
            if (got > 0) from_cache = 1;
        }
    }

    if (!s_cancel && !s_shutdown && s_active_gen == my_gen) {
        memset(parsed, 0, sizeof(*parsed));
        snprintf(parsed->track_id, sizeof(parsed->track_id), "%s", track_id);
        if (got > 0) {
            int nlines = lyrics_parse_text(raw, parsed);
            if (nlines > 0) {
                parsed->status = YM_LYRICS_READY;
                snprintf(parsed->source, sizeof(parsed->source), "%s",
                         source[0] ? source : "web");
                if (!from_cache) {
                    int clean_v3 = (!prefer_lrclib || strcmp(parsed->source, "yandex") != 0) &&
                                   !lyrics_looks_censored(raw);
                    lyrics_write_cache(track_id, parsed->source,
                                       parsed->is_synced, clean_v3, raw);
                }
                logLine("lyrics: ready track='%s' lines=%d synced=%d src=%s\n",
                        track_id, nlines, parsed->is_synced, parsed->source);
            } else {
                parsed->status = YM_LYRICS_NOT_FOUND;
            }
        } else {
            parsed->status = YM_LYRICS_NOT_FOUND;
            logLine("lyrics: not found track='%s'\n", track_id);
        }

        lyrics_lock();
        if (s_active_gen == my_gen) {
            memcpy(&s_snap, parsed, sizeof(s_snap));
        }
        lyrics_unlock();
    }

    free(raw);
    free(parsed);
    logger_flush();
    net_tls_cancel_unbind();
    return 0;
}

static void lyrics_reap_or_join(int wait_join)
{
    SceKernelThreadRunStatus st;
    SceUInt timeout_us;

    if (s_thread < 0) return;
    st.size = sizeof(st);
    if (sceKernelReferThreadRunStatus(s_thread, &st) == 0 &&
        st.status == PSP_THREAD_STOPPED) {
        sceKernelDeleteThread(s_thread);
        s_thread = -1;
        return;
    }
    if (!wait_join) return;
    s_cancel = 1;
    timeout_us = 3000000U;
    if (sceKernelWaitThreadEnd(s_thread, &timeout_us) == 0) {
        sceKernelDeleteThread(s_thread);
        s_thread = -1;
    }
}

void ym_lyrics_init(void)
{
    if (!s_mutex_ready) {
        if (sceKernelCreateLwMutex(&s_mutex, "ym_lyrics", 0, 0, NULL) == 0) {
            s_mutex_ready = 1;
        }
    }
    s_shutdown = 0;
    s_cancel = 0;
    s_active_gen = 0;
    memset(&s_snap, 0, sizeof(s_snap));
    lyrics_load_config();
    logLine("lyrics: init mode=%d\n", (int)s_mode);
}

int ym_lyrics_quiesce(void)
{
    s_shutdown = 1;
    s_cancel = 1;
    lyrics_reap_or_join(1);
    return (s_thread < 0) ? 0 : -1;
}

void ym_lyrics_shutdown(void)
{
    ym_lyrics_quiesce();
    if (s_mutex_ready) {
        sceKernelDeleteLwMutex(&s_mutex);
        s_mutex_ready = 0;
    }
}

int ym_lyrics_enabled(void)
{
    return s_mode != YM_LYRICS_MODE_OFF ? 1 : 0;
}

void ym_lyrics_set_enabled(int enabled)
{
    ym_lyrics_set_mode(enabled ? YM_LYRICS_MODE_ON : YM_LYRICS_MODE_OFF);
}

int ym_lyrics_get_mode(void)
{
    return (int)s_mode;
}

void ym_lyrics_set_mode(int mode)
{
    if (mode < 0) mode = 0;
    if (mode >= YM_LYRICS_MODE_COUNT) mode = YM_LYRICS_MODE_COUNT - 1;
    if (s_mode == mode) return;
    s_mode = mode;
    lyrics_save_config();
    logLine("lyrics: set mode=%d\n", mode);
    if (mode == YM_LYRICS_MODE_OFF) {
        ym_lyrics_clear();
    }
}

void ym_lyrics_cycle_mode(int dir)
{
    int next = ((int)s_mode + (dir >= 0 ? 1 : YM_LYRICS_MODE_COUNT - 1)) % YM_LYRICS_MODE_COUNT;
    ym_lyrics_set_mode(next);
}

void ym_lyrics_clear(void)
{
    s_cancel = 1;
    lyrics_lock();
    s_active_gen++;
    memset(&s_snap, 0, sizeof(s_snap));
    lyrics_unlock();
}

void ym_lyrics_request(const TrackEntry *track)
{
    int need_start = 0;

    if (s_mode == YM_LYRICS_MODE_OFF || s_shutdown || !track || !track->id[0]) {
        return;
    }

    lyrics_reap_or_join(0);

    lyrics_lock();
    if (strcmp(s_snap.track_id, track->id) == 0 &&
        (s_snap.status == YM_LYRICS_LOADING ||
         s_snap.status == YM_LYRICS_READY ||
         s_snap.status == YM_LYRICS_NOT_FOUND)) {
        lyrics_unlock();
        return;
    }
    lyrics_unlock();

    /* If an old worker is still running for a previous track, cancel and wait next frame. */
    if (s_thread >= 0) {
        s_cancel = 1;
        return;
    }

    lyrics_lock();
    s_active_gen++;
    s_req_gen = s_active_gen;
    snprintf(s_req_track_id, sizeof(s_req_track_id), "%s", track->id);
    snprintf(s_req_title, sizeof(s_req_title), "%s", track->title);
    snprintf(s_req_artist, sizeof(s_req_artist), "%s", track->artist);
    s_req_duration_ms = track->duration_ms;

    memset(&s_snap, 0, sizeof(s_snap));
    s_snap.status = YM_LYRICS_LOADING;
    snprintf(s_snap.track_id, sizeof(s_snap.track_id), "%s", track->id);
    need_start = 1;
    lyrics_unlock();

    if (!need_start) return;

    s_cancel = 0;
    s_thread = sceKernelCreateThread("ym_lyrics", lyrics_worker,
                                     0x22, 48 * 1024, 0, NULL);
    if (s_thread < 0) {
        lyrics_lock();
        s_snap.status = YM_LYRICS_ERROR;
        lyrics_unlock();
        return;
    }
    if (sceKernelStartThread(s_thread, 0, NULL) < 0) {
        sceKernelDeleteThread(s_thread);
        s_thread = -1;
        lyrics_lock();
        s_snap.status = YM_LYRICS_ERROR;
        lyrics_unlock();
    }
}

YmLyricsStatus ym_lyrics_get_status(const char *track_id, int *out_synced)
{
    YmLyricsStatus st = YM_LYRICS_IDLE;
    int synced = 0;

    if (track_id && track_id[0]) {
        lyrics_lock();
        if (strcmp(s_snap.track_id, track_id) == 0) {
            st = s_snap.status;
            synced = s_snap.is_synced;
        }
        lyrics_unlock();
    }
    if (out_synced) *out_synced = synced;
    return st;
}

int ym_lyrics_get_snapshot(const char *track_id, YmLyricsSnapshot *out)
{
    int match = 0;
    if (!out) return 0;
    if (!track_id || !track_id[0]) {
        memset(out, 0, sizeof(*out));
        return 0;
    }
    lyrics_lock();
    if (strcmp(s_snap.track_id, track_id) == 0) {
        memcpy(out, &s_snap, sizeof(*out));
        match = 1;
    } else {
        memset(out, 0, sizeof(*out));
    }
    lyrics_unlock();
    return match;
}
