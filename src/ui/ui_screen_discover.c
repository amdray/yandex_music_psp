/* «Обзор» (Discover) screen:
 * 4 tabs switched with L / R:
 *   0: Для вас (personal playlists: Playlist of the Day, Deja Vu, Premiere, etc.)
 *   1: Чарт    (Top-100 Yandex Music Chart tracks, instant playback)
 *   2: Новинки (New album releases, instant album play)
 *   3: Подборки (Editorial playlists)
 */
#include "ui/ui_screen_discover.h"

#include <pspctrl.h>
#include <pspkernel.h>
#include <pspthreadman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app/artist.h"
#include "app/playlist.h"
#include "app/track.h"
#include "core/logger.h"
#include "fonts/text.h"
#include "services/album_play.h"
#include "services/cover_manager.h"
#include "services/library.h"
#include "services/locale.h"
#include "services/net_tls.h"
#include "services/playback_controller.h"
#include "services/playback_queue.h"
#include "services/token_loader.h"
#include "services/ym_api_discover.h"
#include "services/ym_uncensored.h"
#include "ui/ui_common.h"
#include "ui/ui_draw.h"
#include "ui/ui_icon_atlas.h"
#include "ui/ui_screens.h"

#define DISC_TAB_COUNT 4
#define DISC_VISIBLE   5

static int s_tab = 0;
static int s_selected[DISC_TAB_COUNT];
static int s_scroll[DISC_TAB_COUNT];
static int s_loaded[DISC_TAB_COUNT]; /* 0=idle, 1=loading, 2=ready, -1=error */
static int s_generation = 0;

static PlaylistEntry    s_personal[YM_DISCOVER_PERSONAL_MAX];
static int              s_personal_n = 0;

static TrackEntry       s_chart_tracks[YM_DISCOVER_CHART_MAX];
static int              s_chart_pos[YM_DISCOVER_CHART_MAX];
static int              s_chart_n = 0;

static ArtistAlbumEntry s_releases[YM_DISCOVER_RELEASES_MAX];
static int              s_releases_n = 0;

static PlaylistEntry    s_playlists[YM_DISCOVER_PLAYLISTS_MAX];
static int              s_playlists_n = 0;

static SceUID s_tid = -1;
static volatile int s_cancel = 0;
static int s_worker_tab = -1;
static char s_token[256];
static int s_opening_album = 0;
static int s_last_cov_tab = -1;
static int s_last_cov_start = -1;

static int discover_tab_count(int tab)
{
    switch (tab) {
    case 0: return s_personal_n;
    case 1: return s_chart_n;
    case 2: return s_releases_n;
    case 3: return s_playlists_n;
    default: return 0;
    }
}

static void discover_join_worker(void)
{
    SceUInt timeout_us;
    if (s_tid < 0) return;
    timeout_us = 6000000U;
    if (sceKernelWaitThreadEnd(s_tid, &timeout_us) == 0) {
        sceKernelDeleteThread(s_tid);
        s_tid = -1;
    }
}

static void discover_reap_worker(void)
{
    SceKernelThreadRunStatus st;
    if (s_tid < 0) return;
    st.size = sizeof(st);
    if (sceKernelReferThreadRunStatus(s_tid, &st) == 0 &&
        st.status == PSP_THREAD_STOPPED) {
        sceKernelDeleteThread(s_tid);
        s_tid = -1;
    }
}

static int discover_worker(SceSize args, void *argp)
{
    YmApiContext ctx;
    int tab = s_worker_tab;

    (void)args;
    (void)argp;
    net_tls_cancel_bind(&s_cancel);
    ctx.oauth_token = s_token;
    ctx.timeout_ms = 0;

    if (tab == 0) {
        int pn = 0, rn = 0, pln = 0;
        if (ym_api_discover_landing(&ctx,
                                    s_personal, YM_DISCOVER_PERSONAL_MAX, &pn,
                                    s_releases_n == 0 ? s_releases : NULL,
                                    YM_DISCOVER_RELEASES_MAX, &rn,
                                    s_playlists_n == 0 ? s_playlists : NULL,
                                    YM_DISCOVER_PLAYLISTS_MAX, &pln) == 0) {
            s_personal_n = pn;
            s_loaded[0] = 2;
            /* Pre-populate preview releases/playlists if empty. */
            if (s_releases_n == 0 && rn > 0) s_releases_n = rn;
            if (s_playlists_n == 0 && pln > 0) s_playlists_n = pln;
        } else {
            s_loaded[0] = -1;
        }
    } else if (tab == 1) {
        int cn = ym_api_discover_chart(&ctx, s_chart_tracks, s_chart_pos,
                                       YM_DISCOVER_CHART_MAX);
        if (cn >= 0) {
            s_chart_n = cn;
            s_loaded[1] = 2;
        } else {
            s_loaded[1] = -1;
        }
    } else if (tab == 2) {
        int rn = ym_api_discover_new_releases(&ctx, s_releases, YM_DISCOVER_RELEASES_MAX);
        if (rn > 0) {
            s_releases_n = rn;
            s_loaded[2] = 2;
        } else if (s_releases_n > 0) {
            s_loaded[2] = 2;
        } else {
            s_loaded[2] = -1;
        }
    } else if (tab == 3) {
        int pln = ym_api_discover_new_playlists(&ctx, s_playlists, YM_DISCOVER_PLAYLISTS_MAX);
        if (pln > 0) {
            s_playlists_n = pln;
            s_loaded[3] = 2;
        } else if (s_playlists_n > 0) {
            s_loaded[3] = 2;
        } else {
            s_loaded[3] = -1;
        }
    }

    memset(s_token, 0, sizeof(s_token));
    net_tls_cancel_unbind();
    return 0;
}

static void discover_ensure_tab_loaded(int tab)
{
    if (tab < 0 || tab >= DISC_TAB_COUNT) return;
    if (s_loaded[tab] == 1 || s_loaded[tab] == 2) return;
    discover_reap_worker();
    if (s_tid >= 0) return;

    if (token_loader_read(s_token, sizeof(s_token)) != 0) {
        s_loaded[tab] = -1;
        return;
    }
    s_cancel = 0;
    s_worker_tab = tab;
    s_loaded[tab] = 1;
    s_tid = sceKernelCreateThread("ym_discover", discover_worker,
                                  0x18, 64 * 1024, 0, NULL);
    if (s_tid < 0) {
        memset(s_token, 0, sizeof(s_token));
        s_loaded[tab] = -1;
        return;
    }
    if (sceKernelStartThread(s_tid, 0, NULL) < 0) {
        sceKernelDeleteThread(s_tid);
        s_tid = -1;
        memset(s_token, 0, sizeof(s_token));
        s_loaded[tab] = -1;
    }
}

static void discover_request_covers(void)
{
    int tab = s_tab;
    int count;
    int start;
    int end;
    int i;

    if (tab < 0 || tab >= DISC_TAB_COUNT) return;
    count = discover_tab_count(tab);
    start = s_scroll[tab];

    if (count <= 0) return;
    if (s_last_cov_tab == s_tab && s_last_cov_start == start) return;
    s_last_cov_tab = s_tab;
    s_last_cov_start = start;

    end = start + DISC_VISIBLE + 2;
    if (end > count) end = count;

    for (i = start; i < end; i++) {
        CoverPriority pri = (i < start + DISC_VISIBLE)
                                ? COVER_PRIORITY_VISIBLE : COVER_PRIORITY_NEARBY;
        if (s_tab == 0 && s_personal[i].cover_uri[0]) {
            cover_manager_request_cover(COVER_ENTITY_PLAYLIST,
                                        s_personal[i].playlist_id,
                                        s_personal[i].cover_uri, pri, NULL);
        } else if (s_tab == 1 && s_chart_tracks[i].cover_uri[0] &&
                   s_chart_tracks[i].album_id != 0) {
            cover_manager_request_cover(COVER_ENTITY_ALBUM,
                                        s_chart_tracks[i].album_id,
                                        s_chart_tracks[i].cover_uri, pri, NULL);
        } else if (s_tab == 2 && s_releases[i].cover_uri[0] &&
                   s_releases[i].album_id != 0) {
            cover_manager_request_cover(COVER_ENTITY_ALBUM,
                                        s_releases[i].album_id,
                                        s_releases[i].cover_uri, pri, "30x30");
        } else if (s_tab == 3 && s_playlists[i].cover_uri[0]) {
            cover_manager_request_cover(COVER_ENTITY_PLAYLIST,
                                        s_playlists[i].playlist_id,
                                        s_playlists[i].cover_uri, pri, NULL);
        }
    }
}

void ui_screen_discover_on_enter(AppState *state)
{
    (void)state;
    s_opening_album = 0;
    s_last_cov_tab = -1;
    s_last_cov_start = -1;
    discover_ensure_tab_loaded(s_tab);
}

void ui_screen_discover_on_exit(AppState *state)
{
    (void)state;
    s_cancel = 1;
    discover_join_worker();
    if (s_worker_tab >= 0 && s_worker_tab < DISC_TAB_COUNT &&
        s_loaded[s_worker_tab] == 1) {
        s_loaded[s_worker_tab] = 0;
    }
}

void ui_screen_discover_update(AppState *state)
{
    char first_id[40];
    int rc;

    discover_reap_worker();
    discover_ensure_tab_loaded(s_tab);
    if (s_loaded[s_tab] == 2) {
        discover_request_covers();
    }

    rc = album_play_poll(first_id, sizeof(first_id));
    if (rc == 1) {
        memset(&state->now_playing_track, 0, sizeof(state->now_playing_track));
        snprintf(state->now_playing_track.id, sizeof(state->now_playing_track.id),
                 "%s", first_id);
        s_opening_album = 0;
        ui_screens_navigate(state, SCREEN_NOW_PLAYING);
        playback_controller_request_play_current();
    } else if (rc == -1) {
        s_opening_album = 0;
    }
}

static void discover_play_chart(AppState *state, int index, int shuffle)
{
    TrackRef refs[YM_DISCOVER_CHART_MAX];
    int i;
    PlaybackQueueDraft *draft;

    if (s_chart_n <= 0) return;
    if (index < 0 || index >= s_chart_n) index = 0;

    for (i = 0; i < s_chart_n; i++) {
        memset(&refs[i], 0, sizeof(refs[i]));
        snprintf(refs[i].id, sizeof(refs[i].id), "%s", s_chart_tracks[i].id);
        refs[i].album_id = s_chart_tracks[i].album_id;
    }

    s_generation++;
    draft = playback_queue_prepare(refs, s_chart_n, shuffle ? -1 : index,
                                   PLAYBACK_QUEUE_SOURCE_NONE, 0, s_generation);
    if (!draft) return;
    playback_queue_commit(draft);

    if (shuffle) {
        memset(&state->now_playing_track, 0, sizeof(state->now_playing_track));
    } else {
        state->now_playing_track = s_chart_tracks[index];
    }
    ui_screens_navigate(state, SCREEN_NOW_PLAYING);
    if (shuffle) {
        playback_controller_request_play_current();
    } else {
        playback_controller_request_play_prepared(&s_chart_tracks[index]);
    }
}

void ui_screen_discover_handle_input(AppState *state, const InputState *input)
{
    int count = discover_tab_count(s_tab);

    if (input->pressed & PSP_CTRL_LTRIGGER) {
        s_tab = (s_tab + DISC_TAB_COUNT - 1) % DISC_TAB_COUNT;
        s_last_cov_tab = -1;
        discover_ensure_tab_loaded(s_tab);
        return;
    }
    if (input->pressed & PSP_CTRL_RTRIGGER) {
        s_tab = (s_tab + 1) % DISC_TAB_COUNT;
        s_last_cov_tab = -1;
        discover_ensure_tab_loaded(s_tab);
        return;
    }

    if (input->pressed & PSP_CTRL_UP) {
        if (s_selected[s_tab] > 0) {
            s_selected[s_tab]--;
            if (s_selected[s_tab] < s_scroll[s_tab]) {
                s_scroll[s_tab] = s_selected[s_tab];
            }
        }
    }
    if (input->pressed & PSP_CTRL_DOWN) {
        if (count > 0 && s_selected[s_tab] < count - 1) {
            s_selected[s_tab]++;
            if (s_selected[s_tab] >= s_scroll[s_tab] + DISC_VISIBLE) {
                s_scroll[s_tab] = s_selected[s_tab] - DISC_VISIBLE + 1;
            }
        }
    }

    if ((input->pressed & PSP_CTRL_TRIANGLE) && s_loaded[s_tab] == -1) {
        s_loaded[s_tab] = 0;
        discover_ensure_tab_loaded(s_tab);
        return;
    }

    if (input->pressed & (PSP_CTRL_CROSS | PSP_CTRL_SQUARE)) {
        int sel = s_selected[s_tab];
        int is_sq = (input->pressed & PSP_CTRL_SQUARE) != 0;
        if (count <= 0 || sel < 0 || sel >= count) return;

        if (s_tab == 0 || s_tab == 3) {
            const PlaylistEntry *pl = (s_tab == 0) ? &s_personal[sel] : &s_playlists[sel];
            /* Pass tab=1 so library_open_playlist uses pl->owner_uid! */
            if (library_open_playlist(state, pl, 1, sel) == 0) {
                if (is_sq) ui_screens_play_playlist(state, -1);
                else ui_screens_navigate(state, SCREEN_TRACK_LIST);
            }
        } else if (s_tab == 1) {
            discover_play_chart(state, sel, is_sq);
        } else if (s_tab == 2 && !is_sq && !album_play_busy()) {
            char tok[256];
            int aid = s_releases[sel].album_id;
            if (aid > 0 && token_loader_read(tok, sizeof(tok)) == 0) {
                album_play_start(tok, aid);
                memset(tok, 0, sizeof(tok));
                s_opening_album = 1;
            }
        }
    }
}

void ui_screen_discover_render(const AppState *state)
{
    static const LocaleKey kTabKeys[DISC_TAB_COUNT] = {
        LOCALE_TAB_FOR_YOU,
        LOCALE_TAB_CHART,
        LOCALE_TAB_NEW_RELEASES,
        LOCALE_TAB_EDITORIAL
    };
    float tx = 16.0f;
    int t, i, start, end, count;

    (void)state;
    ui_draw_clear(UI_COLOR_BACKGROUND);
    ui_common_draw_header(locale_get(LOCALE_SCREEN_DISCOVER));

    /* Tab bar (L/R). */
    for (t = 0; t < DISC_TAB_COUNT; t++) {
        const char *lbl = locale_get(kTabKeys[t]);
        float lw = text_measure_width(lbl);
        u32 col = (t == s_tab) ? UI_COLOR_PRIMARY : UI_COLOR_INACTIVE;
        ui_draw_text(tx, 43.0f, lbl, col);
        if (t == s_tab) {
            ui_draw_rect(tx, 58.0f, lw, 2.0f, UI_COLOR_ACCENT);
        }
        tx += lw + 14.0f;
    }

    int tab = s_tab;
    if (tab < 0 || tab >= DISC_TAB_COUNT) tab = 0;

    count = discover_tab_count(tab);
    if (s_loaded[tab] == 1 && count == 0) {
        ui_draw_text(16.0f, 74.0f, "...", UI_COLOR_ACCENT);
        return;
    }
    if (count == 0) {
        ui_draw_text(16.0f, 74.0f, locale_get(LOCALE_SCREEN_EMPTY), UI_COLOR_ACTIVE);
        return;
    }

    start = s_scroll[tab];
    if (start < 0) start = 0;
    end = start + DISC_VISIBLE;
    if (end > count) end = count;

    for (i = start; i < end; i++) {
        float y = 68.0f + (float)(i - start) * 39.0f;
        int is_sel = (i == s_selected[tab]);
        u32 title_col = is_sel ? UI_COLOR_PRIMARY : UI_COLOR_ACTIVE;
        char line1[256];
        char line2[128];

        if (is_sel) {
            ui_draw_rect(16.0f, y - 2.0f, 5.0f, 32.0f, UI_COLOR_ACCENT);
        }

        if (s_tab == 0 || s_tab == 3) {
            const PlaylistEntry *pl = (s_tab == 0) ? &s_personal[i] : &s_playlists[i];
            if (!cover_manager_draw_cover(COVER_ENTITY_PLAYLIST, pl->playlist_id,
                                          NULL, 26, (int)y, 30, 30) &&
                cover_manager_is_loading(COVER_ENTITY_PLAYLIST, pl->playlist_id, NULL)) {
                ui_draw_rect(26.0f, y, 30.0f, 30.0f, UI_COLOR_INACTIVE);
            }
            text_render_clipped(62.0f, y, pl->title, title_col, 410.0f);
            if (pl->track_count >= 0 && pl->owner_name[0]) {
                snprintf(line2, sizeof(line2), "%d %s \xE2\x80\xA2 %s",
                         pl->track_count, locale_get(LOCALE_PLAYLIST_TRACKS),
                         pl->owner_name);
            } else if (pl->track_count >= 0) {
                snprintf(line2, sizeof(line2), "%d %s",
                         pl->track_count, locale_get(LOCALE_PLAYLIST_TRACKS));
            } else {
                snprintf(line2, sizeof(line2), "%s", pl->owner_name);
            }
            text_render_clipped(62.0f, y + 16.0f, line2, UI_COLOR_INACTIVE, 410.0f);
        } else if (s_tab == 1) {
            const TrackEntry *tr = &s_chart_tracks[i];
            int unc = ym_uncensored_enabled() && ym_uncensored_has_track(tr->id);
            float tx_row = 62.0f;
            float tw_row = 410.0f;
            if (!cover_manager_draw_cover(COVER_ENTITY_ALBUM, tr->album_id,
                                          NULL, 26, (int)y, 30, 30) &&
                cover_manager_is_loading(COVER_ENTITY_ALBUM, tr->album_id, NULL)) {
                ui_draw_rect(26.0f, y, 30.0f, 30.0f, UI_COLOR_INACTIVE);
            }
            if (unc && ui_icon_atlas_draw("in_lyud", 62, (int)y, UI_COLOR_ACCENT) == 0) {
                tx_row = 79.0f;
                tw_row = 393.0f;
            }
            snprintf(line1, sizeof(line1), "#%d %s - %s",
                     s_chart_pos[i] > 0 ? s_chart_pos[i] : (i + 1),
                     tr->artist[0] ? tr->artist : "?",
                     tr->title);
            text_render_clipped(tx_row, y, line1, title_col, tw_row);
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
            const ArtistAlbumEntry *al = &s_releases[i];
            if (!cover_manager_draw_cover(COVER_ENTITY_ALBUM, al->album_id,
                                          NULL, 26, (int)y, 30, 30) &&
                cover_manager_is_loading(COVER_ENTITY_ALBUM, al->album_id, NULL)) {
                ui_draw_rect(26.0f, y, 30.0f, 30.0f, UI_COLOR_INACTIVE);
            }
            text_render_clipped(62.0f, y, al->title, title_col, 410.0f);
            if (al->version[0] && al->year > 0) {
                snprintf(line2, sizeof(line2), "%s \xE2\x80\xA2 %d",
                         al->version, al->year);
            } else if (al->version[0]) {
                snprintf(line2, sizeof(line2), "%s", al->version);
            } else if (al->year > 0) {
                snprintf(line2, sizeof(line2), "%d", al->year);
            } else {
                line2[0] = '\0';
            }
            text_render_clipped(62.0f, y + 16.0f, line2, UI_COLOR_INACTIVE, 410.0f);
        }
    }

    if (s_opening_album) {
        ui_draw_text(16.0f, 254.0f, "...", UI_COLOR_ACCENT);
    }
}
