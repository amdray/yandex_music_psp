/* «Скачанные» (Offline Cache) screen:
 * Scans cache_music/ on Memory Stick and resolves metadata offline via track_meta_store.
 *   X        = play selected cached track (builds offline queue of all cached tracks)
 *   Square   = play all cached tracks shuffled
 *   Triangle = delete selected cached file from Memory Stick
 */
#include "ui/ui_screen_downloads.h"

#include <pspctrl.h>
#include <pspiofilemgr.h>
#include <pspkernel.h>
#include <pspthreadman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/fs.h"
#include "core/logger.h"
#include "fonts/text.h"
#include "services/cover_manager.h"
#include "services/locale.h"
#include "services/playback_controller.h"
#include "services/playback_queue.h"
#include "services/track_meta_store.h"
#include "services/ym_uncensored.h"
#include "ui/ui_common.h"
#include "ui/ui_draw.h"
#include "ui/ui_icon_atlas.h"
#include "ui/ui_screens.h"

#define DL_MAX_ITEMS 256
#define DL_VISIBLE   5

typedef struct CachedTrackItem {
    char filename[64];
    char track_id[TRACK_ID_SIZE];
    char codec[8];
    int  is_uncensored;
    unsigned int size_bytes;
    int  has_meta;
    TrackEntry meta;
} CachedTrackItem;

static CachedTrackItem *s_items = NULL;
static int s_count = 0;
static int s_selected = 0;
static int s_scroll = 0;
static int s_loading = 0;
static int s_generation = 0;
static unsigned int s_total_kb = 0;
static SceUID s_tid = -1;
static int s_last_cov_start = -1;
static int s_last_cov_count = -1;

static int parse_cache_filename(const char *name, char *out_id, size_t id_sz,
                                char *out_codec, size_t codec_sz, int *out_unc)
{
    const char *dot;
    const char *ext;
    size_t id_len;

    if (!name || name[0] == '.') return 0;
    /* Ignore temporary incomplete downloads. */
    {
        size_t nlen = strlen(name);
        if (nlen >= 5 && strcmp(name + nlen - 5, ".part") == 0) return 0;
    }
    dot = strchr(name, '.');
    if (!dot || dot == name) return 0;
    id_len = (size_t)(dot - name);
    if (id_len >= id_sz) return 0;
    memcpy(out_id, name, id_len);
    out_id[id_len] = '\0';

    ext = strrchr(name, '.');
    if (!ext || !ext[1]) return 0;
    ext++;
    if (strcmp(ext, "flac") == 0) {
        snprintf(out_codec, codec_sz, "FLAC");
    } else if (strcmp(ext, "mp3") == 0) {
        snprintf(out_codec, codec_sz, "MP3");
    } else if (strcmp(ext, "aac") == 0 || strcmp(ext, "mp4") == 0) {
        snprintf(out_codec, codec_sz, "AAC");
    } else {
        return 0;
    }

    if (out_unc) {
        *out_unc = (strstr(name, ".u.") != NULL) ? 1 : 0;
    }
    return 1;
}

static int dl_scan_worker(SceSize args, void *argp)
{
    char dir_abs[512];
    SceUID dfd;
    CachedTrackItem *list;
    int count = 0;
    unsigned int total_kb = 0;

    (void)args;
    (void)argp;

    list = (CachedTrackItem *)calloc(DL_MAX_ITEMS, sizeof(CachedTrackItem));
    if (!list) {
        s_loading = 0;
        return 0;
    }

    if (fs_make_abs_path("cache_music", dir_abs, sizeof(dir_abs)) == 0) {
        dfd = sceIoDopen(dir_abs);
        if (dfd >= 0) {
            SceIoDirent ent;
            for (;;) {
                memset(&ent, 0, sizeof(ent));
                if (sceIoDread(dfd, &ent) <= 0) break;
                if (count >= DL_MAX_ITEMS) break;
                if (FIO_S_ISDIR(ent.d_stat.st_mode)) continue;
                if (!parse_cache_filename(ent.d_name,
                                          list[count].track_id, sizeof(list[count].track_id),
                                          list[count].codec, sizeof(list[count].codec),
                                          &list[count].is_uncensored)) {
                    continue;
                }
                snprintf(list[count].filename, sizeof(list[count].filename),
                         "%.63s", ent.d_name);
                list[count].size_bytes = (unsigned int)ent.d_stat.st_size;
                total_kb += (unsigned int)(ent.d_stat.st_size / 1024);

                if (track_meta_store_load_for(list[count].track_id, 0,
                                              &list[count].meta, 0) == 0) {
                    list[count].has_meta = 1;
                    list[count].meta.available = 1;
                }
                count++;
            }
            sceIoDclose(dfd);
        }
    }

    free(s_items);
    s_items = list;
    s_count = count;
    s_total_kb = total_kb;
    if (s_selected >= s_count) s_selected = s_count > 0 ? s_count - 1 : 0;
    if (s_scroll > s_selected) s_scroll = s_selected;
    if (s_scroll < 0) s_scroll = 0;
    s_loading = 0;
    logLine("downloads: scanned %d cached tracks (%u KB)\n", count, total_kb);
    return 0;
}

static void dl_reap(int join)
{
    SceKernelThreadRunStatus st;
    if (s_tid < 0) return;
    st.size = sizeof(st);
    if (sceKernelReferThreadRunStatus(s_tid, &st) == 0 &&
        st.status == PSP_THREAD_STOPPED) {
        sceKernelDeleteThread(s_tid);
        s_tid = -1;
        return;
    }
    if (join) {
        SceUInt timeout_us = 4000000U;
        if (sceKernelWaitThreadEnd(s_tid, &timeout_us) == 0) {
            sceKernelDeleteThread(s_tid);
            s_tid = -1;
        }
    }
}

static void dl_start_scan(void)
{
    dl_reap(1);
    if (s_tid >= 0) return;
    s_loading = 1;
    s_tid = sceKernelCreateThread("dl_scan", dl_scan_worker,
                                  0x1A, 48 * 1024, 0, NULL);
    if (s_tid < 0 || sceKernelStartThread(s_tid, 0, NULL) < 0) {
        if (s_tid >= 0) sceKernelDeleteThread(s_tid);
        s_tid = -1;
        s_loading = 0;
    }
}

void ui_screen_downloads_on_enter(AppState *state)
{
    (void)state;
    s_last_cov_start = -1;
    s_last_cov_count = -1;
    dl_start_scan();
}

void ui_screen_downloads_on_exit(AppState *state)
{
    (void)state;
    dl_reap(1);
}

void ui_screen_downloads_update(AppState *state)
{
    (void)state;
    dl_reap(0);
    if (!s_loading && s_items && s_count > 0 &&
        (s_last_cov_start != s_scroll || s_last_cov_count != s_count)) {
        int i;
        int end = s_scroll + DL_VISIBLE + 2;
        if (end > s_count) end = s_count;
        s_last_cov_start = s_scroll;
        s_last_cov_count = s_count;
        for (i = s_scroll; i < end; i++) {
            const CachedTrackItem *it = &s_items[i];
            if (it->has_meta && it->meta.album_id != 0 && it->meta.cover_uri[0]) {
                cover_manager_request_cover(COVER_ENTITY_ALBUM, it->meta.album_id,
                                            it->meta.cover_uri,
                                            (i < s_scroll + DL_VISIBLE)
                                                ? COVER_PRIORITY_VISIBLE
                                                : COVER_PRIORITY_NEARBY,
                                            NULL);
            }
        }
    }
}

static void dl_play_at(AppState *state, int index, int shuffle)
{
    TrackRef *refs;
    int i;
    PlaybackQueueDraft *draft;

    if (!state || !s_items || s_count <= 0) return;
    if (index < 0 || index >= s_count) index = 0;

    refs = (TrackRef *)calloc((size_t)s_count, sizeof(TrackRef));
    if (!refs) return;
    for (i = 0; i < s_count; i++) {
        snprintf(refs[i].id, sizeof(refs[i].id), "%s", s_items[i].track_id);
        refs[i].album_id = s_items[i].has_meta ? s_items[i].meta.album_id : 0;
    }

    s_generation++;
    draft = playback_queue_prepare(refs, s_count, shuffle ? -1 : index,
                                   PLAYBACK_QUEUE_SOURCE_NONE, 0, s_generation);
    free(refs);
    if (!draft) return;
    playback_queue_commit(draft);

    memset(&state->now_playing_track, 0, sizeof(state->now_playing_track));
    if (!shuffle && s_items[index].has_meta) {
        state->now_playing_track = s_items[index].meta;
        ui_screens_navigate(state, SCREEN_NOW_PLAYING);
        playback_controller_request_play_prepared(&s_items[index].meta);
        return;
    }
    if (!shuffle) {
        snprintf(state->now_playing_track.id, sizeof(state->now_playing_track.id),
                 "%s", s_items[index].track_id);
    }
    ui_screens_navigate(state, SCREEN_NOW_PLAYING);
    playback_controller_request_play_current();
}

void ui_screen_downloads_handle_input(AppState *state, const InputState *input)
{
    if (s_loading) return;

    if (input->pressed & PSP_CTRL_UP) {
        if (s_selected > 0) {
            s_selected--;
            if (s_selected < s_scroll) s_scroll = s_selected;
        }
    }
    if (input->pressed & PSP_CTRL_DOWN) {
        if (s_count > 0 && s_selected < s_count - 1) {
            s_selected++;
            if (s_selected >= s_scroll + DL_VISIBLE) {
                s_scroll = s_selected - DL_VISIBLE + 1;
            }
        }
    }
    if ((input->pressed & PSP_CTRL_TRIANGLE) && s_items && s_count > 0 &&
        s_selected >= 0 && s_selected < s_count) {
        char path[128];
        snprintf(path, sizeof(path), "cache_music/%s", s_items[s_selected].filename);
        if (fs_remove(path) == 0) {
            logLine("downloads: deleted '%s'\n", path);
            dl_start_scan();
        }
        return;
    }
    if ((input->pressed & PSP_CTRL_SQUARE) && s_count > 0) {
        dl_play_at(state, 0, 1);
        return;
    }
    if ((input->pressed & PSP_CTRL_CROSS) && s_count > 0) {
        dl_play_at(state, s_selected, 0);
    }
}

void ui_screen_downloads_render(const AppState *state)
{
    char hdr[96];
    char sub[96];
    int i, start, end;

    (void)state;
    ui_draw_clear(UI_COLOR_BACKGROUND);
    if (s_total_kb >= 1024) {
        unsigned int mb10 = (s_total_kb * 10u + 512u) / 1024u;
        snprintf(hdr, sizeof(hdr), "%s (%d, %u.%u MB)",
                 locale_get(LOCALE_SCREEN_DOWNLOADS), s_count,
                 mb10 / 10u, mb10 % 10u);
    } else {
        snprintf(hdr, sizeof(hdr), "%s (%d)",
                 locale_get(LOCALE_SCREEN_DOWNLOADS), s_count);
    }
    ui_common_draw_header(hdr);

    snprintf(sub, sizeof(sub), "%s", locale_get(LOCALE_DOWNLOADS_HINT));
    ui_draw_text(16.0f, 43.0f, sub, UI_COLOR_INACTIVE);

    if (s_loading) {
        ui_draw_text(16.0f, 70.0f, "...", UI_COLOR_ACCENT);
        return;
    }
    if (!s_items || s_count == 0) {
        ui_draw_text(16.0f, 70.0f, locale_get(LOCALE_DOWNLOADS_EMPTY), UI_COLOR_ACTIVE);
        return;
    }

    start = s_scroll;
    if (start < 0) start = 0;
    end = start + DL_VISIBLE;
    if (end > s_count) end = s_count;

    for (i = start; i < end; i++) {
        float y = 62.0f + (float)(i - start) * 40.0f;
        const CachedTrackItem *it = &s_items[i];
        int is_sel = (i == s_selected);
        char line1[256];
        char line2[128];
        unsigned int mb10 = ((it->size_bytes / 1024u) * 10u + 512u) / 1024u;

        if (is_sel) {
            ui_draw_rect(16.0f, y - 2.0f, 5.0f, 32.0f, UI_COLOR_ACCENT);
        }

        if (it->has_meta && it->meta.album_id != 0) {
            if (!cover_manager_draw_cover(COVER_ENTITY_ALBUM, it->meta.album_id,
                                          NULL, 26, (int)y, 30, 30)) {
                ui_draw_rect(26.0f, y, 30.0f, 30.0f, UI_COLOR_PANEL);
            }
        } else {
            ui_draw_rect(26.0f, y, 30.0f, 30.0f, UI_COLOR_PANEL);
        }

        int unc = it->is_uncensored ||
                  (ym_uncensored_enabled() && ym_uncensored_has_track(it->track_id));
        float tx_row = 62.0f;
        float tw_row = 410.0f;
        if (unc && ui_icon_atlas_draw("in_lyud", 62, (int)y, UI_COLOR_ACCENT) == 0) {
            tx_row = 79.0f;
            tw_row = 393.0f;
        }
        if (it->has_meta && it->meta.title[0]) {
            if (it->meta.artist[0]) {
                snprintf(line1, sizeof(line1), "%.120s - %.120s",
                         it->meta.artist, it->meta.title);
            } else {
                snprintf(line1, sizeof(line1), "%.240s", it->meta.title);
            }
        } else {
            snprintf(line1, sizeof(line1), "Track #%s", it->track_id);
        }
        text_render_clipped(tx_row, y, line1,
                            is_sel ? UI_COLOR_PRIMARY : UI_COLOR_ACTIVE, tw_row);

        if (mb10 >= 10) {
            snprintf(line2, sizeof(line2), "%s \xE2\x80\xA2 %u.%u MB",
                     it->codec, mb10 / 10u, mb10 % 10u);
        } else {
            snprintf(line2, sizeof(line2), "%s \xE2\x80\xA2 %u KB",
                     it->codec, it->size_bytes / 1024u);
        }
        text_render_clipped(62.0f, y + 16.0f, line2, UI_COLOR_INACTIVE, 390.0f);
        if (it->has_meta && it->meta.explicit_content) {
            float ex_x = 62.0f + text_measure_width(line2) + 5.0f;
            if (ex_x + 14.0f <= 476.0f) {
                ui_icon_atlas_draw("in_explicit", (int)ex_x, (int)(y + 15.0f),
                                   is_sel ? UI_COLOR_ACTIVE : UI_COLOR_INACTIVE);
            }
        }
    }
}
