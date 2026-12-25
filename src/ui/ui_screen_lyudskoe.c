/* «ЛЮДСКОЕ» (Uncensored Catalog) screen:
 * Paginated browser over the bundled + online-synced uncensored track catalog.
 *   L / R    = previous / next page (48 tracks per page)
 *   X        = play from selected track (queues current page)
 *   Square   = random 64-track mix across the entire uncensored catalog
 */
#include "ui/ui_screen_lyudskoe.h"

#include <pspctrl.h>
#include <pspkernel.h>
#include <pspthreadman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/logger.h"
#include "fonts/text.h"
#include "services/cover_manager.h"
#include "services/locale.h"
#include "services/net_tls.h"
#include "services/playback_controller.h"
#include "services/playback_queue.h"
#include "services/token_loader.h"
#include "services/track_meta_store.h"
#include "services/ym_api.h"
#include "services/ym_uncensored.h"
#include "ui/ui_common.h"
#include "ui/ui_draw.h"
#include "ui/ui_icon_atlas.h"
#include "ui/ui_screens.h"

#define LYUD_PAGE_SIZE 48
#define LYUD_VISIBLE   5

static int s_page = 0;
static int s_loaded_page = -1;
static int s_selected = 0;
static int s_scroll = 0;
static int s_generation = 0;
static int s_status = 0; /* 0=idle, 1=loading, 2=ready, -1=error */

static TrackRef      s_refs[LYUD_PAGE_SIZE];
static TrackEntry    s_meta[LYUD_PAGE_SIZE];
static unsigned char s_meta_valid[LYUD_PAGE_SIZE];
static int           s_count = 0;

static SceUID s_tid = -1;
static volatile int s_cancel = 0;
static volatile int s_done = 0;
static char s_token[256];
static int s_last_cov_start = -1;
static int s_last_cov_page = -1;
static int s_last_cov_valid = -1;

static void lyud_join_worker(void)
{
    SceUInt timeout_us;
    if (s_tid < 0) return;
    timeout_us = 6000000U;
    if (sceKernelWaitThreadEnd(s_tid, &timeout_us) == 0) {
        sceKernelDeleteThread(s_tid);
        s_tid = -1;
    }
}

static int lyud_poll_finished(void)
{
    SceKernelThreadRunStatus st;
    if (s_tid < 0) return 1;
    st.size = sizeof(st);
    if (sceKernelReferThreadRunStatus(s_tid, &st) == 0 &&
        st.status == PSP_THREAD_STOPPED) {
        sceKernelDeleteThread(s_tid);
        s_tid = -1;
        return 1;
    }
    return 0;
}

static YmApiStreamDecision lyud_hydrate_sink(const TrackRef *ref,
                                             const TrackEntry *entry,
                                             void *user_data)
{
    int k;
    (void)ref;
    (void)user_data;
    if (!entry || !entry->id[0]) return YM_API_STREAM_CONTINUE;
    for (k = 0; k < s_count; k++) {
        if (strcmp(s_refs[k].id, entry->id) == 0) {
            TrackEntry copy = *entry;
            /* Uncensored tracks are playable from mirrors even if YM flags no-rights. */
            copy.available = 1;
            s_meta[k] = copy;
            s_meta_valid[k] = 1;
            s_refs[k].album_id = copy.album_id;
            track_meta_store_put(&s_refs[k], &copy, 0);
        }
    }
    return YM_API_STREAM_CONTINUE;
}

static int lyud_worker(SceSize args, void *argp)
{
    YmApiContext ctx;
    int status = 0;
    int i;

    (void)args;
    (void)argp;
    net_tls_cancel_bind(&s_cancel);

    /* Fill any RAM-cached metadata immediately (zero disk I/O). */
    for (i = 0; i < s_count && !s_cancel; i++) {
        TrackEntry cached;
        if (track_meta_store_get_for(s_refs[i].id, 0, &cached) == 0) {
            cached.available = 1;
            s_meta[i] = cached;
            s_meta_valid[i] = 1;
            s_refs[i].album_id = cached.album_id;
        }
    }

    if (!s_cancel && s_token[0]) {
        ctx.oauth_token = s_token;
        ctx.timeout_ms = 0;
        ym_api_tracks_hydrate_refs(&ctx, s_refs, s_count,
                                   lyud_hydrate_sink, NULL, &status);
    }

    memset(s_token, 0, sizeof(s_token));
    s_done = 1;
    net_tls_cancel_unbind();
    return 0;
}

static int lyud_total_pages(void)
{
    int total = ym_uncensored_browsable_count();
    if (total <= 0) return 0;
    return (total + LYUD_PAGE_SIZE - 1) / LYUD_PAGE_SIZE;
}

static void lyud_start_page(int page)
{
    int total_pages = lyud_total_pages();

    if (total_pages <= 0) {
        s_count = 0;
        s_status = -1;
        return;
    }
    if (page < 0) page = 0;
    if (page >= total_pages) page = total_pages - 1;

    s_cancel = 1;
    lyud_join_worker();
    if (s_tid >= 0) return;

    s_page = page;
    s_loaded_page = page;
    s_selected = 0;
    s_scroll = 0;
    s_last_cov_start = -1;
    s_last_cov_page = -1;
    s_last_cov_valid = -1;
    memset(s_meta_valid, 0, sizeof(s_meta_valid));

    s_count = ym_uncensored_copy_page(page * LYUD_PAGE_SIZE, s_refs, LYUD_PAGE_SIZE);
    if (s_count <= 0) {
        s_status = -1;
        return;
    }

    if (token_loader_read(s_token, sizeof(s_token)) != 0) {
        s_token[0] = '\0';
    }
    s_cancel = 0;
    s_done = 0;
    s_status = 1;
    s_tid = sceKernelCreateThread("lyud_page", lyud_worker,
                                  0x18, 64 * 1024, 0, NULL);
    if (s_tid < 0 || sceKernelStartThread(s_tid, 0, NULL) < 0) {
        if (s_tid >= 0) sceKernelDeleteThread(s_tid);
        s_tid = -1;
        memset(s_token, 0, sizeof(s_token));
        s_status = 2;
    }
}

static void lyud_play_refs(AppState *state, const TrackRef *refs, int count,
                           int index, int shuffle)
{
    PlaybackQueueDraft *draft;
    if (!state || !refs || count <= 0) return;
    if (!ym_uncensored_enabled()) {
        ym_uncensored_set_enabled(1);
    }
    s_generation++;
    draft = playback_queue_prepare(refs, count, shuffle ? -1 : index,
                                   PLAYBACK_QUEUE_SOURCE_NONE, 0, s_generation);
    if (!draft) return;
    playback_queue_commit(draft);

    memset(&state->now_playing_track, 0, sizeof(state->now_playing_track));
    if (!shuffle && index >= 0 && index < count) {
        if (refs == s_refs && s_meta_valid[index]) {
            state->now_playing_track = s_meta[index];
            ui_screens_navigate(state, SCREEN_NOW_PLAYING);
            playback_controller_request_play_prepared(&s_meta[index]);
            return;
        }
        snprintf(state->now_playing_track.id, sizeof(state->now_playing_track.id),
                 "%s", refs[index].id);
    }
    ui_screens_navigate(state, SCREEN_NOW_PLAYING);
    playback_controller_request_play_current();
}

void ui_screen_lyudskoe_on_enter(AppState *state)
{
    (void)state;
    if (s_loaded_page != s_page || s_count == 0) {
        lyud_start_page(s_page);
    }
    s_last_cov_start = -1;
}

void ui_screen_lyudskoe_on_exit(AppState *state)
{
    (void)state;
    s_cancel = 1;
    lyud_join_worker();
}

void ui_screen_lyudskoe_update(AppState *state)
{
    (void)state;
    if (s_status == 1 && lyud_poll_finished() && s_done) {
        s_status = 2;
        s_last_cov_start = -1;
    }

    if (s_count > 0) {
        int i;
        int end = s_scroll + LYUD_VISIBLE + 2;
        int valid_now = 0;
        if (end > s_count) end = s_count;
        for (i = s_scroll; i < end; i++) {
            if (s_meta_valid[i]) valid_now++;
        }
        if (s_last_cov_start != s_scroll || s_last_cov_page != s_page ||
            s_last_cov_valid != valid_now) {
            s_last_cov_start = s_scroll;
            s_last_cov_page = s_page;
            s_last_cov_valid = valid_now;
            for (i = s_scroll; i < end; i++) {
                if (s_meta_valid[i] && s_meta[i].cover_uri[0] && s_meta[i].album_id != 0) {
                    cover_manager_request_cover(COVER_ENTITY_ALBUM, s_meta[i].album_id,
                                                s_meta[i].cover_uri,
                                                (i < s_scroll + LYUD_VISIBLE)
                                                    ? COVER_PRIORITY_VISIBLE
                                                    : COVER_PRIORITY_NEARBY,
                                                NULL);
                }
            }
        }
    }
}

void ui_screen_lyudskoe_handle_input(AppState *state, const InputState *input)
{
    int total_pages = lyud_total_pages();

    if (input->pressed & PSP_CTRL_LTRIGGER) {
        if (s_page > 0) lyud_start_page(s_page - 1);
        return;
    }
    if (input->pressed & PSP_CTRL_RTRIGGER) {
        if (s_page + 1 < total_pages) lyud_start_page(s_page + 1);
        return;
    }
    if (input->pressed & PSP_CTRL_UP) {
        if (s_selected > 0) {
            s_selected--;
            if (s_selected < s_scroll) s_scroll = s_selected;
        }
    }
    if (input->pressed & PSP_CTRL_DOWN) {
        if (s_count > 0 && s_selected < s_count - 1) {
            s_selected++;
            if (s_selected >= s_scroll + LYUD_VISIBLE) {
                s_scroll = s_selected - LYUD_VISIBLE + 1;
            }
        }
    }
    if (input->pressed & PSP_CTRL_SQUARE) {
        TrackRef rnd[64];
        unsigned int seed = (unsigned int)sceKernelGetSystemTimeLow();
        int n = ym_uncensored_copy_random(rnd, 64, seed);
        if (n > 0) {
            logLine("lyudskoe: start random mix count=%d\n", n);
            lyud_play_refs(state, rnd, n, 0, 1);
        }
        return;
    }
    if ((input->pressed & PSP_CTRL_CROSS) && s_count > 0) {
        lyud_play_refs(state, s_refs, s_count, s_selected, 0);
    }
}

void ui_screen_lyudskoe_render(const AppState *state)
{
    char hdr[96];
    char sub[96];
    int total = ym_uncensored_browsable_count();
    int total_pages = lyud_total_pages();
    int i, start, end;

    (void)state;
    ui_draw_clear(UI_COLOR_BACKGROUND);
    snprintf(hdr, sizeof(hdr), "%s (%d)",
             locale_get(LOCALE_MENU_LYUDSKOE), total);
    ui_common_draw_header(hdr);

    if (total_pages > 0) {
        snprintf(sub, sizeof(sub), "%s %d/%d  |  %s",
                 locale_get(LOCALE_LYUDSKOE_PAGE),
                 s_page + 1, total_pages,
                 locale_get(LOCALE_LYUDSKOE_SHUFFLE_HINT));
        ui_draw_text(16.0f, 43.0f, sub, UI_COLOR_INACTIVE);
    }

    if (s_count == 0) {
        ui_draw_text(16.0f, 70.0f, locale_get(LOCALE_SCREEN_EMPTY), UI_COLOR_ACTIVE);
        return;
    }

    start = s_scroll;
    if (start < 0) start = 0;
    end = start + LYUD_VISIBLE;
    if (end > s_count) end = s_count;

    for (i = start; i < end; i++) {
        float y = 62.0f + (float)(i - start) * 40.0f;
        int is_sel = (i == s_selected);
        char line1[256];
        char line2[128];

        if (is_sel) {
            ui_draw_rect(16.0f, y - 2.0f, 5.0f, 32.0f, UI_COLOR_ACCENT);
        }
        if (s_meta_valid[i]) {
            const TrackEntry *tr = &s_meta[i];
            float tx_row = 62.0f;
            float tw_row = 410.0f;
            if (!cover_manager_draw_cover(COVER_ENTITY_ALBUM, tr->album_id, NULL,
                                          26, (int)y, 30, 30) &&
                cover_manager_is_loading(COVER_ENTITY_ALBUM, tr->album_id, NULL)) {
                ui_draw_rect(26.0f, y, 30.0f, 30.0f, UI_COLOR_INACTIVE);
            }
            if (ui_icon_atlas_draw("in_lyud", 62, (int)y, UI_COLOR_ACCENT) == 0) {
                tx_row = 79.0f;
                tw_row = 393.0f;
            }
            if (tr->artist[0]) {
                snprintf(line1, sizeof(line1), "%s - %s", tr->artist, tr->title);
            } else {
                snprintf(line1, sizeof(line1), "%s", tr->title);
            }
            text_render_clipped(tx_row, y, line1,
                                is_sel ? UI_COLOR_PRIMARY : UI_COLOR_ACTIVE, tw_row);
            {
                int dur_s = tr->duration_ms > 0 ? tr->duration_ms / 1000 : 0;
                snprintf(line2, sizeof(line2), "%d:%02d%s%s",
                         dur_s / 60, dur_s % 60,
                         tr->genre[0] ? " \xE2\x80\xA2 " : "",
                         tr->genre);
                text_render_clipped(62.0f, y + 16.0f, line2, UI_COLOR_INACTIVE, 390.0f);
                if (tr->explicit_content) {
                    float ex_x = 62.0f + text_measure_width(line2) + 5.0f;
                    if (ex_x + 14.0f <= 476.0f) {
                        ui_icon_atlas_draw("in_explicit", (int)ex_x, (int)(y + 15.0f),
                                           is_sel ? UI_COLOR_ACTIVE : UI_COLOR_INACTIVE);
                    }
                }
            }
        } else {
            float tx_row = 62.0f;
            float tw_row = 410.0f;
            ui_draw_rect(26.0f, y, 30.0f, 30.0f, UI_COLOR_PANEL);
            if (ui_icon_atlas_draw("in_lyud", 62, (int)(y + 6.0f), UI_COLOR_ACCENT) == 0) {
                tx_row = 79.0f;
                tw_row = 393.0f;
            }
            snprintf(line1, sizeof(line1), "#%s%s",
                     s_refs[i].id, s_status == 1 ? " ..." : "");
            text_render_clipped(tx_row, y + 6.0f, line1,
                                is_sel ? UI_COLOR_PRIMARY : UI_COLOR_INACTIVE, tw_row);
        }
    }
}
