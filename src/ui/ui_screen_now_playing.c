#include "services/playback_queue.h"
#include "services/last_play.h"
#include "ui/ui_screen_now_playing.h"
#include "ui/ui_draw.h"
#include "ui/ui_common.h"
#include "ui/ui_glow_bg.h"
#include "ui/ui_icon_atlas.h"
#include "ui/ui_idle.h"
#include <math.h>
#include "ui/ui_layout.h"
#include "ui/ui_screens.h"
#include "hal/hal_gfx_config.h"
#include "hal/hal_gpu.h"
#include "services/locale.h"
#include "services/track_like.h"
#include "services/wave.h"
#include "services/audio_cache.h"
#include "services/audio_player.h"
#include "services/cover_now_playing.h"
#include "services/playback_controller.h"
#include "services/ym_lyrics.h"
#include "services/ym_uncensored.h"
#include "ui/ui_wave_carousel.h"
#include "core/logger.h"
#include "app/app_state.h"
#include "fonts/text.h"
#include <pspctrl.h>
#include <pspgu.h>
#include <pspkernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char         s_marquee_track[40] = {0};
static u64          s_marquee_start_us = 0;

static void format_sample_rate(int sample_rate, char *out, size_t out_size)
{
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (sample_rate <= 0) return;

    if ((sample_rate % 1000) == 0) {
        snprintf(out, out_size, "%d kHz", sample_rate / 1000);
    } else {
        /* Без %f: dtoa newlib не потокобезопасен (см. core/libc_runtime.h). */
        int khz10 = (sample_rate + 50) / 100;
        snprintf(out, out_size, "%d.%d kHz", khz10 / 10, khz10 % 10);
    }
}

static void draw_now_playing_bottom_bar(const UiLayoutWidget *status_widget,
                                        const char *status)
{
    UiLayoutWidget bar;
    bar = ui_layout_slot_now_playing__bottom_bar;
    ui_draw_rect(bar.x, bar.y, bar.w, bar.h, bar.color);
    if (status) {
        float width = text_measure_width(status);
        ui_draw_text(status_widget->x +
                         (status_widget->w - width) * 0.5f,
                     status_widget->y +
                         (status_widget->h - 14.0f) * 0.5f,
                     status, status_widget->color);
    }
}

static void draw_now_playing_format(const UiLayoutWidget *codec_widget,
                                    const UiLayoutWidget *detail_widget,
                                    const UiLayoutWidget *sample_rate_widget,
                                    const AudioPlayerSnapshot *snapshot)
{
    char format_detail[24];
    char sample_rate[24];
    const char *codec_icon;
    int is_flac = strcmp(snapshot->codec, "flac") == 0;
    int is_mp3 = strcmp(snapshot->codec, "mp3") == 0;
    int is_aac = strcmp(snapshot->codec, "aac") == 0;
    int icon_width;
    int icon_height;
    u32 badge_color = snapshot->is_uncensored ? UI_COLOR_ACCENT : codec_widget->color;
    u32 detail_color = snapshot->is_uncensored ? UI_COLOR_ACCENT : detail_widget->color;

    format_detail[0] = '\0';
    if (is_flac) {
        if (snapshot->bits_per_sample > 0) {
            snprintf(format_detail, sizeof(format_detail), "%d %s",
                     snapshot->bits_per_sample, locale_get(LOCALE_UNIT_BIT));
        }
    } else if ((is_mp3 || is_aac) && snapshot->bitrate_kbps > 0) {
        snprintf(format_detail, sizeof(format_detail), "%d kbps",
                 snapshot->bitrate_kbps);
    }
    format_sample_rate(snapshot->sample_rate, sample_rate, sizeof(sample_rate));

    codec_icon = is_mp3 ? "in_mp3" : (is_aac ? "in_aac" : (is_flac ? "in_flac" : NULL));
    if (codec_icon && ui_icon_atlas_get_size(codec_icon, &icon_width,
                                             &icon_height) == 0) {
        int icon_x = (int)codec_widget->x + ((int)codec_widget->w - icon_width) / 2;
        int icon_y = (int)codec_widget->y + ((int)codec_widget->h - icon_height) / 2;
        ui_icon_atlas_draw(codec_icon, icon_x, icon_y, badge_color);
    } else if (is_flac) {
        const char *flac_label = "FLAC";
        float w = text_measure_width(flac_label);
        ui_draw_text(codec_widget->x + (codec_widget->w - w) * 0.5f,
                     codec_widget->y + (codec_widget->h - 14.0f) * 0.5f,
                     flac_label, badge_color);
    }
    if (format_detail[0]) {
        ui_draw_text(detail_widget->x + detail_widget->w -
                         text_measure_width(format_detail), detail_widget->y,
                     format_detail, detail_color);
    }
    if (sample_rate[0]) {
        ui_draw_text(sample_rate_widget->x, sample_rate_widget->y,
                     sample_rate, sample_rate_widget->color);
    }
}

static void draw_perimeter_piece(float x, float y, int side, int start,
                                 int length, int thickness, u32 color)
{
    int perimeter = side * 4;
    int pos = start % perimeter;
    while (length > 0) {
        int edge = pos / side;
        int offset = pos % side;
        int take = side - offset;
        if (take > length) take = length;
        if (edge == 0) {
            ui_draw_rect(x + offset, y, (float)take, (float)thickness, color);
        } else if (edge == 1) {
            ui_draw_rect(x + side - thickness, y + offset,
                         (float)thickness, (float)take, color);
        } else if (edge == 2) {
            ui_draw_rect(x + side - offset - take, y + side - thickness,
                         (float)take, (float)thickness, color);
        } else {
            ui_draw_rect(x, y + side - offset - take,
                         (float)thickness, (float)take, color);
        }
        length -= take;
        pos = (pos + take) % perimeter;
    }
}

static void draw_cover_activity(float cover_x, float cover_y, float cover_size,
                                u32 color)
{
    const int gap = 2;
    const int thickness = 2;
    const int side = (int)cover_size + (gap + thickness) * 2;
    const int perimeter = side * 4;
    const int segment = side * 3 / 4;
    u64 now_us = sceKernelGetSystemTimeWide();
    int start = (int)((now_us / 4000ULL) % (u64)perimeter);
    draw_perimeter_piece(cover_x - gap - thickness,
                         cover_y - gap - thickness,
                         side, start, segment, thickness, color);
}

static void format_duration(int duration_ms, char *out, size_t out_size)
{
    if (duration_ms < 0) {
        snprintf(out, out_size, "-");
        return;
    }
    int total_seconds = duration_ms / 1000;
    int minutes = total_seconds / 60;
    int seconds = total_seconds % 60;
    snprintf(out, out_size, "%d:%02d", minutes, seconds);
}

static const char *audio_player_bottom_status(AudioPlayerState state)
{
    switch (state) {
        case AUDIO_PLAYER_OPENING:   return "Opening";
        case AUDIO_PLAYER_BUFFERING: return "Buffering";
        case AUDIO_PLAYER_ERROR:     return "Error";
        default:                     return NULL;
    }
}

static void draw_progress_time(const UiLayoutWidget *widget,
                               const AudioPlayerSnapshot *snapshot)
{
    int clamped_position_ms;
    char elapsed_str[16];
    char total_str[16];
    float total_width;

    if (!widget || !snapshot || snapshot->duration_ms <= 0) return;

    clamped_position_ms = snapshot->position_ms;
    if (clamped_position_ms < 0) clamped_position_ms = 0;
    if (clamped_position_ms > snapshot->duration_ms)
        clamped_position_ms = snapshot->duration_ms;

    format_duration(clamped_position_ms, elapsed_str, sizeof(elapsed_str));
    format_duration(snapshot->duration_ms, total_str, sizeof(total_str));
    total_width = text_measure_width(total_str);
    ui_draw_text(widget->x, widget->y, elapsed_str, widget->color);
    ui_draw_text(widget->x + widget->w - total_width, widget->y,
                 total_str, widget->color);
}

static void draw_progress_fill(const UiLayoutWidget *widget,
                               const AudioPlayerSnapshot *snapshot,
                               const AudioCacheStatus *cache_status,
                               const char *track_id)
{
    int clamped_position_ms;
    float progress;
    float filled_width;
    float buffered_progress = 0.0f;
    float buffered_width;

    if (!widget || !snapshot || snapshot->duration_ms <= 0) return;

    clamped_position_ms = snapshot->position_ms;
    if (clamped_position_ms < 0) clamped_position_ms = 0;
    if (clamped_position_ms > snapshot->duration_ms)
        clamped_position_ms = snapshot->duration_ms;

    progress = (float)clamped_position_ms / (float)snapshot->duration_ms;
    if (progress < 0.0f) progress = 0.0f;
    if (progress > 1.0f) progress = 1.0f;
    filled_width = widget->w * progress;

    if (cache_status && track_id && strcmp(cache_status->track_id, track_id) == 0) {
        if (cache_status->content_length > 0 && cache_status->downloaded_bytes > 0) {
            buffered_progress = (float)cache_status->downloaded_bytes /
                                (float)cache_status->content_length;
        } else if (cache_status->complete || cache_status->state == AUDIO_CACHE_READY) {
            buffered_progress = 1.0f;
        }
        if (buffered_progress < 0.0f) buffered_progress = 0.0f;
        if (buffered_progress > 1.0f) buffered_progress = 1.0f;
    }
    buffered_width = widget->w * buffered_progress;

    ui_draw_rect(widget->x, widget->y, widget->w, widget->h,
                 widget->background_color);
    if (buffered_width > 0.0f) {
        ui_draw_rect(widget->x, widget->y, buffered_width, widget->h,
                     widget->secondary_color);
    }
    if (filled_width > 0.0f) {
        ui_draw_rect(widget->x, widget->y, filled_width, widget->h,
                     widget->color);
    }
}

static char s_last_requested_track_id[128] = {0};
static int s_last_selected_index = -1;
static char s_last_loaded_track_id[128] = {0};
static char s_last_cover_uri[96] = {0};
static int s_glow_pal_album = 0;  /* альбом, из которого взята палитра свечения */

/* Lyrics view state on Now Playing (toggled with X, scrolled with UP/DOWN). */
static int s_lyrics_open = 0;
static int s_lyrics_user_override = 0;
static char s_lyrics_cached_track[TRACK_ID_SIZE] = {0};
static YmLyricsStatus s_lyrics_cached_status = YM_LYRICS_IDLE;
static YmLyricsSnapshot s_lyrics_snap;
static float s_lyrics_scroll_px = 0.0f;
static float s_lyrics_manual_px = 0.0f;
static u64 s_lyrics_manual_until_us = 0;

/* Pre-wrapped visual rows rebuilt only when lyrics snapshot changes. */
#define NP_LYRICS_WRAP_MAX 512
typedef struct NpWrappedRow {
    short line_idx;
    unsigned short off;
    unsigned short len;
    float width_px;
} NpWrappedRow;
static NpWrappedRow s_wrapped_rows[NP_LYRICS_WRAP_MAX];
static int s_wrapped_count = 0;

static void np_lyrics_rebuild_wrap(float max_w)
{
    int li;
    s_wrapped_count = 0;
    if (s_lyrics_snap.status != YM_LYRICS_READY || s_lyrics_snap.line_count <= 0) {
        return;
    }
    for (li = 0; li < s_lyrics_snap.line_count && s_wrapped_count < NP_LYRICS_WRAP_MAX; li++) {
        const YmLyricsLine *ln = &s_lyrics_snap.lines[li];
        const char *str = s_lyrics_snap.text_pool + ln->off;
        size_t rem = ln->len;
        size_t pos = 0;

        if (rem == 0) {
            s_wrapped_rows[s_wrapped_count].line_idx = (short)li;
            s_wrapped_rows[s_wrapped_count].off = ln->off;
            s_wrapped_rows[s_wrapped_count].len = 0;
            s_wrapped_rows[s_wrapped_count].width_px = 0.0f;
            s_wrapped_count++;
            continue;
        }
        while (pos < rem && s_wrapped_count < NP_LYRICS_WRAP_MAX) {
            char probe[256];
            size_t take = 0;
            size_t last_space = 0;
            size_t cur = pos;

            while (cur < rem) {
                unsigned char ch = (unsigned char)str[cur];
                size_t step = 1;
                if ((ch & 0xE0u) == 0xC0u && cur + 1 < rem) step = 2;
                else if ((ch & 0xF0u) == 0xE0u && cur + 2 < rem) step = 3;
                else if ((ch & 0xF8u) == 0xF0u && cur + 3 < rem) step = 4;
                if ((cur - pos) + step >= sizeof(probe)) break;

                memcpy(probe, str + pos, (cur - pos) + step);
                probe[(cur - pos) + step] = '\0';
                if (text_measure_width(probe) > max_w) {
                    break;
                }
                cur += step;
                take = cur - pos;
                if (ch == ' ' || ch == '\t') {
                    last_space = take;
                }
            }
            if (take == 0) {
                /* Single glyph wider than max_w: consume one UTF-8 char. */
                unsigned char ch = (unsigned char)str[pos];
                take = 1;
                if ((ch & 0xE0u) == 0xC0u && pos + 1 < rem) take = 2;
                else if ((ch & 0xF0u) == 0xE0u && pos + 2 < rem) take = 3;
            } else if (pos + take < rem && last_space > 0) {
                take = last_space;
            }
            {
                char wbuf[256];
                size_t draw_len = take;
                while (draw_len > 0 && (str[pos + draw_len - 1] == ' ' ||
                                        str[pos + draw_len - 1] == '\t')) {
                    draw_len--;
                }
                if (draw_len >= sizeof(wbuf)) draw_len = sizeof(wbuf) - 1;
                memcpy(wbuf, str + pos, draw_len);
                wbuf[draw_len] = '\0';
                s_wrapped_rows[s_wrapped_count].line_idx = (short)li;
                s_wrapped_rows[s_wrapped_count].off = (unsigned short)(ln->off + pos);
                s_wrapped_rows[s_wrapped_count].len = (unsigned short)draw_len;
                s_wrapped_rows[s_wrapped_count].width_px = text_measure_width(wbuf);
                s_wrapped_count++;
            }
            pos += take;
            while (pos < rem && (str[pos] == ' ' || str[pos] == '\t')) pos++;
        }
    }
}

static void np_lyrics_draw_panel(const AudioPlayerSnapshot *snap,
                                 const TrackEntry *track)
{
    const float px = 14.0f;
    const float py = 22.0f;
    const float pw = 230.0f;
    const float ph = 226.0f;
    const float vp_y = 44.0f;
    const float vp_h = 200.0f;
    const float row_h = 16.0f;
    const float text_x = px + 10.0f;
    const float text_w = pw - 16.0f;
    u64 now_us = sceKernelGetSystemTimeWide();
    char hdr_right[32];

    /* Translucent dark glass backdrop over the album cover (high contrast even on white covers). */
    ui_draw_rect(px, py, pw, ph, 0xE8101116u);
    ui_draw_rect(px, py, pw, 1.0f, 0xFF3A3D48u);
    ui_draw_rect(px, py + ph - 1.0f, pw, 1.0f, 0xFF3A3D48u);
    ui_draw_rect(px, py, 1.0f, ph, 0xFF3A3D48u);
    ui_draw_rect(px + pw - 1.0f, py, 1.0f, ph, 0xFF3A3D48u);
    ui_draw_rect(px + 1.0f, py + 20.0f, pw - 2.0f, 1.0f, 0xFF2C2F38u);

    ui_draw_text(px + 8.0f, py + 4.0f,
                 locale_get(LOCALE_LYRICS_TITLE), UI_COLOR_ACCENT);

    hdr_right[0] = '\0';
    if (s_lyrics_snap.status == YM_LYRICS_READY &&
        strcmp(s_lyrics_snap.track_id, track->id) == 0) {
        const char *src_lbl = (strcmp(s_lyrics_snap.source, "lrclib") == 0)
                                  ? "LRCLIB"
                                  : (strcmp(s_lyrics_snap.source, "yandex") == 0
                                         ? "YM" : "CACHE");
        snprintf(hdr_right, sizeof(hdr_right), "%s %s",
                 s_lyrics_snap.is_synced ? "LRC" : "TXT", src_lbl);
    } else if (s_lyrics_snap.status == YM_LYRICS_LOADING) {
        snprintf(hdr_right, sizeof(hdr_right), "...");
    }
    if (hdr_right[0]) {
        float rw = text_measure_width(hdr_right);
        ui_draw_text(px + pw - rw - 6.0f, py + 4.0f,
                     hdr_right, UI_COLOR_INACTIVE);
    }

    if (strcmp(s_lyrics_snap.track_id, track->id) != 0 ||
        s_lyrics_snap.status == YM_LYRICS_IDLE ||
        s_lyrics_snap.status == YM_LYRICS_LOADING) {
        ui_draw_text(text_x, vp_y + 80.0f,
                     locale_get(LOCALE_LYRICS_LOADING), UI_COLOR_ACTIVE);
        return;
    }
    if (s_lyrics_snap.status != YM_LYRICS_READY || s_wrapped_count <= 0) {
        ui_draw_text(text_x, vp_y + 80.0f,
                     locale_get(LOCALE_LYRICS_NOT_FOUND), UI_COLOR_INACTIVE);
        return;
    }

    {
        int active_line = -1;
        int active_first_row = -1;
        int active_last_row = -1;
        int r;
        int pos_ms = (snap && strcmp(snap->track_id, track->id) == 0) ? snap->position_ms : 0;
        float karaoke_progress = 0.0f;
        float active_total_px = 0.0f;
        float total_h = (float)s_wrapped_count * row_h;
        float max_scroll = total_h - vp_h;
        float target_scroll = 0.0f;

        if (max_scroll < 0.0f) max_scroll = 0.0f;

        if (s_lyrics_snap.is_synced && snap &&
            strcmp(snap->track_id, track->id) == 0) {
            int sync_ms = pos_ms + 120;
            int li;
            for (li = 0; li < s_lyrics_snap.line_count; li++) {
                if (s_lyrics_snap.lines[li].time_ms <= sync_ms) {
                    active_line = li;
                } else {
                    break;
                }
            }
            if (active_line >= 0) {
                int line_start_ms = s_lyrics_snap.lines[active_line].time_ms;
                int line_end_ms = snap->duration_ms > line_start_ms ? snap->duration_ms : (line_start_ms + 3500);
                int next_li;
                int span_ms;
                for (next_li = active_line + 1; next_li < s_lyrics_snap.line_count; next_li++) {
                    if (s_lyrics_snap.lines[next_li].time_ms > line_start_ms) {
                        line_end_ms = s_lyrics_snap.lines[next_li].time_ms;
                        break;
                    }
                }
                span_ms = line_end_ms - line_start_ms;
                if (span_ms < 500) span_ms = 500;
                if (span_ms > 7500) span_ms = 7500;
                /* Natural vocal finish slightly ahead of the next line breath pause. */
                span_ms = (span_ms * 90) / 100;
                if (span_ms < 400) span_ms = 400;
                karaoke_progress = (float)(sync_ms - line_start_ms) / (float)span_ms;
                if (karaoke_progress < 0.0f) karaoke_progress = 0.0f;
                if (karaoke_progress > 1.0f) karaoke_progress = 1.0f;

                for (r = 0; r < s_wrapped_count; r++) {
                    if (s_wrapped_rows[r].line_idx == active_line) {
                        if (active_first_row < 0) active_first_row = r;
                        active_last_row = r;
                        active_total_px += s_wrapped_rows[r].width_px;
                    }
                }
            }
        }

        if (now_us < s_lyrics_manual_until_us) {
            target_scroll = s_lyrics_manual_px;
        } else if (active_first_row >= 0) {
            float mid_row = 0.5f * (float)(active_first_row + active_last_row);
            target_scroll = mid_row * row_h - vp_h * 0.38f;
        } else if (!s_lyrics_snap.is_synced && snap &&
                   strcmp(snap->track_id, track->id) == 0 &&
                   snap->duration_ms > 0) {
            float frac = (float)snap->position_ms / (float)snap->duration_ms;
            if (frac < 0.0f) frac = 0.0f;
            if (frac > 1.0f) frac = 1.0f;
            target_scroll = max_scroll * frac;
        }
        if (target_scroll < 0.0f) target_scroll = 0.0f;
        if (target_scroll > max_scroll) target_scroll = max_scroll;
        if (s_lyrics_manual_px < 0.0f) s_lyrics_manual_px = 0.0f;
        if (s_lyrics_manual_px > max_scroll) s_lyrics_manual_px = max_scroll;

        s_lyrics_scroll_px += (target_scroll - s_lyrics_scroll_px) * 0.22f;
        if (fabsf(target_scroll - s_lyrics_scroll_px) < 0.5f) {
            s_lyrics_scroll_px = target_scroll;
        }

        {
            const int vp_sc_x = (int)px + 2;
            const int vp_sc_y = (int)vp_y;
            const int vp_sc_w = (int)pw - 4;
            const int vp_sc_h = (int)vp_h;
            float active_lit_px = karaoke_progress * active_total_px;
            float active_accum_px = 0.0f;

            hal_gpu_set_scissor(vp_sc_x, vp_sc_y, vp_sc_w, vp_sc_h);

            /* Yandex-style 3-dot intro countdown in the lyrics header before line 0 enters. */
            if (s_lyrics_snap.is_synced && active_line < 0 &&
                s_lyrics_snap.line_count > 0 && s_lyrics_snap.lines[0].time_ms > 600 &&
                pos_ms >= 0 && pos_ms < s_lyrics_snap.lines[0].time_ms) {
                float intro_frac = (float)pos_ms / (float)s_lyrics_snap.lines[0].time_ms;
                float dot_x = px + 8.0f + text_measure_width(locale_get(LOCALE_LYRICS_TITLE)) + 8.0f;
                int d;
                hal_gpu_set_scissor((int)px, (int)py, (int)pw, (int)ph);
                for (d = 0; d < 3; d++) {
                    float thr = (float)(d + 1) / 4.0f;
                    u32 dcol = (intro_frac >= thr) ? UI_COLOR_ACCENT : 0x66FFFFFFu;
                    ui_draw_rect(dot_x + (float)d * 8.0f, py + 8.0f, 4.0f, 4.0f, dcol);
                }
                hal_gpu_set_scissor(vp_sc_x, vp_sc_y, vp_sc_w, vp_sc_h);
            }

            /* Unified highlight pill + karaoke sweep bar behind the active line block. */
            if (active_first_row >= 0 && active_last_row >= active_first_row) {
                float by0 = vp_y + (float)active_first_row * row_h - s_lyrics_scroll_px - 2.0f;
                float bh = (float)(active_last_row - active_first_row + 1) * row_h + 4.0f;
                if (by0 + bh >= vp_y && by0 <= vp_y + vp_h) {
                    float bar_w = (pw - 16.0f) * karaoke_progress;
                    ui_draw_rect(px + 3.0f, by0, pw - 6.0f, bh, 0x2200D5FFu);
                    ui_draw_rect(px + 4.0f, by0 + 1.0f, 2.0f, bh - 2.0f, UI_COLOR_ACCENT);
                    ui_draw_rect(text_x, by0 + bh - 2.0f, pw - 16.0f, 1.5f, 0x33FFFFFFu);
                    if (bar_w > 0.5f) {
                        ui_draw_rect(text_x, by0 + bh - 2.0f, bar_w, 1.5f, UI_COLOR_ACCENT);
                    }
                }
            }

            for (r = 0; r < s_wrapped_count; r++) {
                float ry = vp_y + (float)r * row_h - s_lyrics_scroll_px;
                char linebuf[256];
                int li = s_wrapped_rows[r].line_idx;
                size_t clen;

                if (s_wrapped_rows[r].len == 0) continue;

                clen = s_wrapped_rows[r].len;
                if (clen >= sizeof(linebuf)) clen = sizeof(linebuf) - 1;
                memcpy(linebuf, s_lyrics_snap.text_pool + s_wrapped_rows[r].off, clen);
                linebuf[clen] = '\0';

                if (active_line >= 0 && li == active_line) {
                    float rw = s_wrapped_rows[r].width_px;
                    float row_lit = active_lit_px - active_accum_px;
                    active_accum_px += rw;

                    if (ry + row_h < vp_y || ry > vp_y + vp_h) continue;

                    if (row_lit < 0.0f) row_lit = 0.0f;
                    if (row_lit > rw) row_lit = rw;

                    /* Pass 1: unsung part of active line (soft dimmed white). */
                    text_render_clipped(text_x, ry, linebuf, 0xFF7A7E8Au, text_w);

                    /* Pass 2: karaoke swept portion in bright luminous white/gold glow! */
                    if (row_lit > 0.5f) {
                        int sx0 = (int)text_x;
                        int sw = (int)(row_lit + 1.5f);
                        int sy0 = (int)ry - 2;
                        int sy1 = (int)(ry + row_h + 2.0f);
                        if (sx0 < vp_sc_x) {
                            sw -= (vp_sc_x - sx0);
                            sx0 = vp_sc_x;
                        }
                        if (sx0 + sw > vp_sc_x + vp_sc_w) {
                            sw = (vp_sc_x + vp_sc_w) - sx0;
                        }
                        if (sy0 < vp_sc_y) sy0 = vp_sc_y;
                        if (sy1 > vp_sc_y + vp_sc_h) sy1 = vp_sc_y + vp_sc_h;
                        if (sw > 0 && sy1 > sy0) {
                            hal_gpu_set_scissor(sx0, sy0, sw, sy1 - sy0);
                            text_set_shadow(1);
                            text_render_clipped(text_x, ry, linebuf, 0xFFFFFFFFu, text_w);
                            text_set_shadow(0);
                            hal_gpu_set_scissor(vp_sc_x, vp_sc_y, vp_sc_w, vp_sc_h);
                        }
                    }
                } else {
                    u32 col;
                    if (ry + row_h < vp_y || ry > vp_y + vp_h) continue;
                    if (active_line >= 0) {
                        col = (li < active_line) ? 0xFF565962u : 0xFF9EA2AEu;
                    } else {
                        col = UI_COLOR_ACTIVE;
                    }
                    text_render_clipped(text_x, ry, linebuf, col, text_w);
                }
            }
            hal_gpu_set_scissor(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT);
        }

        /* Subtle scroll thumb on the right edge of the lyrics panel. */
        if (max_scroll > 1.0f) {
            float thumb_h = vp_h * (vp_h / total_h);
            float thumb_y;
            if (thumb_h < 18.0f) thumb_h = 18.0f;
            thumb_y = vp_y + (vp_h - thumb_h) * (s_lyrics_scroll_px / max_scroll);
            ui_draw_rect(px + pw - 3.0f, thumb_y, 2.0f, thumb_h, 0x8800D5FFu);
        }
    }
}

/* Холд влево/вправо = перемотка, короткое нажатие = команда назад/вперёд.
 * Тап срабатывает на отпускании (до 450 мс), иначе seek-повторы. */
#define NAV_HOLD_US 450000ULL
#define NAV_SEEK_REPEAT_US 300000ULL
#define NAV_SEEK_STEP_MS 10000
static unsigned long long s_nav_t0 = 0;
static int s_nav_dir = 0;
static int s_nav_seeking = 0;
static unsigned long long s_nav_last = 0;

void ui_screen_now_playing_on_exit(AppState *state)
{
    (void)state;
    s_nav_t0 = 0;
    s_nav_dir = 0;
    s_nav_seeking = 0;
    s_nav_last = 0;
    carousel_close();
}

int ui_screen_now_playing_content_ready(AppState *state)
{
    TrackEntry track;
    int ready;

    if (!state) return -1;
    ready = playback_controller_prepare_current(&track);
    if (ready > 0) {
        memcpy(&state->now_playing_track, &track, sizeof(track));
    }
    return ready;
}

// Pointer caching: кэшируем указатель на обложку, чтобы не искать в кеше каждый кадр

void ui_screen_now_playing_update(AppState *state)
{
    const TrackEntry *track;
    AudioPlayerSnapshot audio;

    /* Keep state->now_playing_track in sync with the controller's current track.
     * Automatic advance (prefetch swap) updates g_playback.current_track but
     * not state->now_playing_track, which is only set on manual track selection. */
    if (g_playback.current_track.id[0] != '\0' &&
        (strcmp(state->now_playing_track.id, g_playback.current_track.id) != 0 ||
         /* Восстановление: id уже стоит, а метаданные докатились позже. */
         (state->now_playing_track.title[0] == '\0' &&
          g_playback.current_track.title[0] != '\0'))) {
        memcpy(&state->now_playing_track, &g_playback.current_track, sizeof(TrackEntry));
    }

    track = &state->now_playing_track;
    glow_bg_set_accent(track->id[0] ? track->accent_color : 0);
    if (track->id[0] != '\0') {
        if (s_last_selected_index != state->track_ui.track_selected) {
            s_last_selected_index = state->track_ui.track_selected;
            s_last_requested_track_id[0] = '\0';
        }

        if (strcmp(s_last_loaded_track_id, track->id) != 0) {
            strncpy(s_last_loaded_track_id, track->id,
                    sizeof(s_last_loaded_track_id) - 1);
            s_last_loaded_track_id[sizeof(s_last_loaded_track_id) - 1] = '\0';
            s_last_cover_uri[0] = '\0';
            glow_bg_pulse();
            logLine("np: track change -> glow pulse id='%s'\n", track->id);

            if (track->cover_uri[0] && track->album_id != 0) {
                cover_now_playing_request_load(track->album_id, track->cover_uri);
                snprintf(s_last_cover_uri, sizeof(s_last_cover_uri),
                         "%s", track->cover_uri);
            } else {
                cover_now_playing_clear();
            }
        } else if (track->cover_uri[0] && track->album_id != 0 &&
                   strcmp(s_last_cover_uri, track->cover_uri) != 0) {
            /* Тот же трек, но обложка появилась позже (восстановление
             * после перезапуска): запросить сейчас, иначе пусто навсегда. */
            cover_now_playing_request_load(track->album_id, track->cover_uri);
            snprintf(s_last_cover_uri, sizeof(s_last_cover_uri),
                     "%s", track->cover_uri);
            logLine("np: late cover request track_id='%s'\n", track->id);
        }

        /* A restored paused session has no audio worker to open this gate, so
         * its current cover may run immediately. Ordinary playback still
         * keeps cover I/O behind the first submitted audio block. */
        cover_now_playing_process_pending(
            playback_controller_get_restored_pause(track->id, NULL));

    } else if (s_last_loaded_track_id[0]) {
        s_last_loaded_track_id[0] = '\0';
        s_last_cover_uri[0] = '\0';
        cover_now_playing_clear();
    }

    /* Свечение реагирует на воспроизведение и лайк; пульс при смене трека
     * поднимается в точке обновления s_last_loaded_track_id. */
    if (track->id[0] != '\0') {
        glow_bg_set_liked(track_like_is_on(track->id));

        /* Палитра вайб-фона — из декодированной обложки (как в Яндексе).
         * Один раз на обложку, после её загрузки. */
        if (track->album_id != 0 && track->album_id != s_glow_pal_album) {
            const NowPlayingCover *glow_cover =
                cover_now_playing_get_for(track->album_id, track->cover_uri);
            if (glow_cover && glow_cover->rgba_data && glow_cover->loaded) {
                glow_bg_set_cover(glow_cover->rgba_data, glow_cover->w,
                                  glow_cover->h, glow_cover->stride_bytes);
                s_glow_pal_album = track->album_id;
                logLine("np: glow palette from cover album_id=%d\n",
                        track->album_id);
            }
        }
    }
    audio_player_get_snapshot(&audio);
    glow_bg_set_playing(audio.state == AUDIO_PLAYER_PLAYING);

    if (carousel_is_open()) {
        carousel_update(state);
    }

    /* Sync lyrics open state with Display setting when user didn't override. */
    {
        int lyr_mode = ym_lyrics_get_mode();
        if (lyr_mode == YM_LYRICS_MODE_OFF) {
            s_lyrics_open = 0;
            s_lyrics_user_override = 0;
        } else if (lyr_mode == YM_LYRICS_MODE_ALWAYS && !s_lyrics_user_override) {
            s_lyrics_open = 1;
        }
    }

    if (track->id[0] != '\0' && ym_lyrics_enabled()) {
        int can_fetch = s_lyrics_open ||
                        audio.state == AUDIO_PLAYER_PLAYING ||
                        audio.state == AUDIO_PLAYER_PAUSED ||
                        playback_controller_get_restored_pause(track->id, NULL);
        if (can_fetch && track->title[0]) {
            ym_lyrics_request(track);
        }
        {
            YmLyricsStatus st = ym_lyrics_get_status(track->id, NULL);
            if (strcmp(s_lyrics_cached_track, track->id) != 0 ||
                st != s_lyrics_cached_status) {
                snprintf(s_lyrics_cached_track, sizeof(s_lyrics_cached_track),
                         "%s", track->id);
                s_lyrics_cached_status = st;
                ym_lyrics_get_snapshot(track->id, &s_lyrics_snap);
                s_lyrics_scroll_px = 0.0f;
                s_lyrics_manual_px = 0.0f;
                s_lyrics_manual_until_us = 0;
                np_lyrics_rebuild_wrap(214.0f);
            }
        }
    } else if (s_lyrics_cached_track[0]) {
        s_lyrics_cached_track[0] = '\0';
        s_lyrics_cached_status = YM_LYRICS_IDLE;
        s_wrapped_count = 0;
    }
}

void ui_screen_now_playing_handle_input(AppState *state, const InputState *input)
{
    unsigned long long now = sceKernelGetSystemTimeWide();

    if (input->buttons) idle_note_activity();
    if (carousel_is_open()) {
        carousel_input(state, input);
        return;
    }
    if (input->pressed & PSP_CTRL_CIRCLE) {
        if (s_lyrics_open && ym_lyrics_get_mode() != YM_LYRICS_MODE_ALWAYS) {
            s_lyrics_open = 0;
            s_lyrics_user_override = 1;
            return;
        }
        ui_screens_pop_screen(state);
        return;
    }
    if (input->pressed & PSP_CTRL_LTRIGGER) {
        carousel_open(state);
        return;
    }
    if (input->pressed & PSP_CTRL_CROSS) {
        if (!ym_lyrics_enabled()) {
            ym_lyrics_set_mode(YM_LYRICS_MODE_ON);
        }
        s_lyrics_open = !s_lyrics_open;
        s_lyrics_user_override = 1;
        logLine("np: lyrics toggle open=%d\n", s_lyrics_open);
        if (s_lyrics_open && state->now_playing_track.id[0]) {
            ym_lyrics_request(&state->now_playing_track);
        }
        return;
    }
    if (s_lyrics_open && (input->pressed & (PSP_CTRL_UP | PSP_CTRL_DOWN))) {
        if (now >= s_lyrics_manual_until_us) {
            s_lyrics_manual_px = s_lyrics_scroll_px;
        }
        if (input->pressed & PSP_CTRL_UP) {
            s_lyrics_manual_px -= 36.0f;
        } else {
            s_lyrics_manual_px += 36.0f;
        }
        if (s_lyrics_manual_px < 0.0f) s_lyrics_manual_px = 0.0f;
        s_lyrics_manual_until_us = now + 4500000ULL;
        return;
    }
    if (input->pressed & PSP_CTRL_SQUARE) {
        if (playback_queue_set_order_mode(PLAYBACK_ORDER_SHUFFLE) == 0)
            last_play_save();
    } else if (input->pressed & PSP_CTRL_TRIANGLE) {
        track_like_request_toggle(state->currentUser.uid,
                                  state->now_playing_track.id);
    } else if (input->pressed & PSP_CTRL_START) {
        playback_controller_request_toggle_pause();
    } else if (input->pressed & PSP_CTRL_RIGHT) {
        s_nav_t0 = now;
        s_nav_dir = +1;
        s_nav_seeking = 0;
    } else if (input->pressed & PSP_CTRL_LEFT) {
        s_nav_t0 = now;
        s_nav_dir = -1;
        s_nav_seeking = 0;
    }

    /* Холд-автомат соседних треков/перемотки (каждый кадр). */
    if (s_nav_t0 != 0) {
        int bit = (s_nav_dir < 0) ? PSP_CTRL_LEFT : PSP_CTRL_RIGHT;
        if (input->buttons & bit) {
            if (!s_nav_seeking && now - s_nav_t0 >= NAV_HOLD_US) {
                s_nav_seeking = 1;
                s_nav_last = 0;
                logLine("now_playing: seek hold dir=%d\n", s_nav_dir);
            }
            if (s_nav_seeking &&
                (s_nav_last == 0 || now - s_nav_last >= NAV_SEEK_REPEAT_US)) {
                s_nav_last = now;
                playback_controller_request_seek_relative(s_nav_dir * NAV_SEEK_STEP_MS);
            }
        } else {
            if (!s_nav_seeking) {
                if (s_nav_dir < 0) {
                    playback_controller_request_previous();
                } else {
                    playback_controller_request_next();
                }
            }
            s_nav_t0 = 0;
            s_nav_dir = 0;
            s_nav_seeking = 0;
        }
    }
}

void ui_screen_now_playing_render(const AppState *state)
{
    AudioPlayerSnapshot player_snapshot;
    AudioCacheStatus cache_status;
    const char *bottom_status = NULL;
    UiLayoutWidget cover_widget;
    UiLayoutWidget title_widget;
    UiLayoutWidget album_widget;
    UiLayoutWidget artists_widget;
    UiLayoutWidget progress_time_widget;
    UiLayoutWidget progress_bar_widget;
    UiLayoutWidget metadata_widget;
    UiLayoutWidget like_widget;
    UiLayoutWidget bottom_status_widget;
    UiLayoutWidget bottom_mp3_widget;
    UiLayoutWidget shuffle_widget;
    UiLayoutWidget bottom_bitrate_widget;
    UiLayoutWidget bottom_sample_rate_widget;

    cover_widget = ui_layout_slot_now_playing__cover;
    title_widget = ui_layout_slot_now_playing__title;
    album_widget = ui_layout_slot_now_playing__album;
    artists_widget = ui_layout_slot_now_playing__artists;
    progress_time_widget = ui_layout_slot_now_playing__progress_time;
    progress_bar_widget = ui_layout_slot_now_playing__progress_bar;
    metadata_widget = ui_layout_slot_now_playing__metadata;
    like_widget = ui_layout_slot_now_playing__like;
    bottom_status_widget = ui_layout_slot_now_playing__bottom_status;
    bottom_mp3_widget = ui_layout_slot_now_playing__bottom_mp3;
    shuffle_widget = ui_layout_slot_now_playing__shuffle;
    bottom_bitrate_widget = ui_layout_slot_now_playing__bottom_bitrate;
    bottom_sample_rate_widget = ui_layout_slot_now_playing__bottom_sample_rate;
    (void)ui_layout_render(&ui_layout_screen_now_playing, NULL, NULL);
    glow_bg_draw(0.0f, 0.0f, 480.0f, 272.0f);

    const float idle_k = idle_step();
    const int glow_style = glow_bg_get_style();
    const int configured_idle_mode = idle_get_mode();
    const int idle_mode = s_lyrics_open || glow_style == GLOW_STYLE_OFF ||
                         (glow_style == GLOW_STYLE_ACCENT &&
                          configured_idle_mode == IDLE_DIM)
                              ? IDLE_OFF : configured_idle_mode;
    const float idle_s = idle_k * idle_k * (3.0f - 2.0f * idle_k);
    const int cover_idle = idle_mode != IDLE_OFF && idle_k > 0.002f;
    int ui_a = 255;
    int cover_a = 255;
    if (idle_mode == IDLE_DIM) {
        ui_a = cover_a = (int)(255.0f * (1.0f - 0.62f * idle_s));
    } else if (idle_mode == IDLE_HIDE) {
        ui_a = cover_a = (int)(255.0f * (1.0f - idle_s));
    } else if (idle_mode == IDLE_COVER) {
        float ts = idle_s * 1.7f;
        ui_a = (int)(255.0f * (1.0f - (ts > 1.0f ? 1.0f : ts)));
    }

    if (state->now_playing_track.id[0] == '\0') {
        ui_draw_text(title_widget.x, title_widget.y,
                     locale_get(LOCALE_SCREEN_EMPTY), album_widget.color);
        draw_now_playing_bottom_bar(&bottom_status_widget, NULL);
        return;
    }

    memset(&player_snapshot, 0, sizeof(player_snapshot));
    memset(&cache_status, 0, sizeof(cache_status));
    audio_player_get_snapshot(&player_snapshot);
    audio_cache_get_status(&cache_status);
    
    const TrackEntry *track = &state->now_playing_track;
    u64 marquee_now_us = sceKernelGetSystemTimeWide();

    if (strcmp(player_snapshot.track_id, track->id) != 0) {
        int paused_position_ms;
        if (playback_controller_get_restored_pause(track->id,
                                                   &paused_position_ms)) {
            memset(&player_snapshot, 0, sizeof(player_snapshot));
            player_snapshot.state = AUDIO_PLAYER_PAUSED;
            player_snapshot.position_ms = paused_position_ms;
            player_snapshot.duration_ms = track->duration_ms;
            snprintf(player_snapshot.track_id,
                     sizeof(player_snapshot.track_id), "%s", track->id);
        }
    }

    int heart_width = 0, heart_height = 0;
    int heart_available = ui_icon_atlas_get_size("in_heart", &heart_width,
                                                &heart_height) == 0;
    UiLayoutWidget heart_bounds = like_widget;
    if (heart_available) {
        heart_bounds.x = (int)like_widget.x + ((int)like_widget.w - heart_width) / 2;
        heart_bounds.y = (int)like_widget.y + ((int)like_widget.h - heart_height + 1) / 2;
        heart_bounds.w = (float)heart_width;
        heart_bounds.h = (float)heart_height;
    }
    const UiLayoutWidget *scrim_widget = &ui_layout_slot_now_playing__text_scrim;
    const UiGlowTextRegion scrim_region = {
        scrim_widget->x, scrim_widget->y,
        scrim_widget->x + scrim_widget->w, scrim_widget->y + scrim_widget->h,
        title_widget.h
    };
    const unsigned int scrim_text_colors[] = {
        track->title[0] ? title_widget.color : 0,
        track->album[0] ? album_widget.color : 0,
        track->artist[0] ? artists_widget.color : 0,
        strcmp(player_snapshot.track_id, track->id) == 0 &&
            player_snapshot.duration_ms > 0 ? progress_time_widget.color : 0,
        track->genre[0] ? metadata_widget.color : 0
    };
    /* Подложка рисуется до обложки и текста. */
    ui_draw_set_alpha(ui_a);
    glow_bg_text_scrim(&scrim_region, scrim_text_colors,
                       sizeof(scrim_text_colors) / sizeof(scrim_text_colors[0]));
    text_set_shadow(1);

    if (strcmp(s_marquee_track, track->id) != 0) {
        snprintf(s_marquee_track, sizeof(s_marquee_track), "%s", track->id);
        s_marquee_start_us = marquee_now_us;
        idle_note_activity();   /* новый трек — показать информацию */
    }
    
    // Draw cover (200x200) - используем кэшированный указатель (без поиска в кеше каждый кадр)
    const NowPlayingCover *cover =
        cover_now_playing_get_for(track->album_id, track->cover_uri);
    if (cover && cover->rgba_data && cover_idle) {
        /* Бездействие: обложка рисуется текстурой — с прозрачностью и растяжением. */
        float cw = (float)cover->w, ch = (float)cover->h;
        float x0 = cover_widget.x, y0 = cover_widget.y;
        float x1 = x0 + (cw < cover_widget.w ? cw : cover_widget.w);
        float y1 = y0 + (ch < cover_widget.h ? ch : cover_widget.h);
        float u0 = 0.0f, v0 = 0.0f, u1 = x1 - x0, v1 = y1 - y0;
        int a = cover_a;
        if (idle_mode == IDLE_COVER) {
            float t = (float)(sceKernelGetSystemTimeWide() / 1000ULL) * 0.001f;
            float zoom = 1.0f + 0.07f * (0.5f + 0.5f * sinf(t * 0.35f));
            float uw = cw / zoom, uh = uw * (272.0f / 480.0f);
            float ucx = cw * 0.5f + 0.04f * cw * sinf(t * 0.21f);
            float ucy = ch * 0.5f + 0.03f * ch * sinf(t * 0.17f + 1.0f);
            float tu0 = ucx - uw * 0.5f, tv0 = ucy - uh * 0.5f;
            float target;
            if (tu0 < 0.0f) tu0 = 0.0f;
            if (tu0 + uw > cw) tu0 = cw - uw;
            if (tv0 < 0.0f) tv0 = 0.0f;
            if (tv0 + uh > ch) tv0 = ch - uh;
            x0 += (0.0f - x0) * idle_s;      x1 += (480.0f - x1) * idle_s;
            y0 += (0.0f - y0) * idle_s;      y1 += (272.0f - y1) * idle_s;
            u1 = u1 + ((tu0 + uw) - u1) * idle_s;
            v1 = v1 + ((tv0 + uh) - v1) * idle_s;
            u0 = tu0 * idle_s;
            v0 = tv0 * idle_s;
            /* «дыхание» прозрачности поверх живого свечения — картинка и эффект смешиваются */
            target = 0.58f + 0.14f * sinf(t * 0.9f) + 0.06f * sinf(t * 2.3f + 0.7f);
            a = (int)(255.0f * (1.0f + (target - 1.0f) * idle_s));
        }
        if (a > 0) {
            ui_draw_cover_quad(cover->rgba_data, cover->stride_bytes / 4, cover->h,
                               u0, v0, u1, v1, x0, y0, x1, y1,
                               0x00FFFFFFu | ((u32)(a > 255 ? 255 : a) << 24));
        }
    } else if (cover && cover->rgba_data) {
        void *dst = hal_gpu_get_draw_buffer_cpu();
        int dst_stride = VRAM_BUFFER_WIDTH;
        int dst_w = SCREEN_WIDTH;
        int dst_h = SCREEN_HEIGHT;
        
        int dst_x = (int)cover_widget.x;
        int dst_y = (int)cover_widget.y;
        int copy_w = (cover->w < (int)cover_widget.w)
                         ? cover->w : (int)cover_widget.w;
        int copy_h = (cover->h < (int)cover_widget.h)
                         ? cover->h : (int)cover_widget.h;
        
        if (dst_x >= 0 && dst_y >= 0 && dst_x + copy_w <= dst_w && dst_y + copy_h <= dst_h) {
            int src_stride_pixels = cover->stride_bytes / 4;
            
            hal_gpu_flush_cache_range(cover->rgba_data, 
                (unsigned int)((size_t)cover->stride_bytes * (size_t)cover->h));
            hal_gpu_copy_image(GU_PSM_8888, 0, 0, copy_w, copy_h, 
                src_stride_pixels, cover->rgba_data, dst_x, dst_y, dst_stride, dst);
        }
    } else if (track->album_id != 0 && cover_now_playing_is_loading()) {
        // Draw placeholder only if cover is actually loading
        ui_draw_rect(cover_widget.x, cover_widget.y,
                     cover_widget.w, cover_widget.h, UI_COLOR_INACTIVE);
    }
    if (cover_now_playing_is_loading()) {
        draw_cover_activity(cover_widget.x, cover_widget.y,
                            cover_widget.w, title_widget.color);
    }
    // Если обложка не загружается (не запрашивалась или ошибка) - не показываем placeholder
    
    // 1. Название трека
    if (track->title[0]) {
        int is_unc = (strcmp(player_snapshot.track_id, track->id) == 0 &&
                      player_snapshot.is_uncensored) ||
                     (ym_uncensored_enabled() &&
                      ym_uncensored_has_track(track->id));
        ui_common_draw_marquee_font_icons(
            TEXT_FONT_UI16, title_widget.x, title_widget.y, title_widget.w,
            track->title, title_widget.color,
            is_unc ? "in_lyud" : NULL, UI_COLOR_ACCENT,
            track->explicit_content ? "in_explicit" : NULL, title_widget.color,
            -2,
            track->version, UI_COLOR_INACTIVE,
            s_marquee_start_us, marquee_now_us);
    }
    
    // 2. Название альбома
    if (track->album[0]) {
        ui_common_draw_marquee(album_widget.x, album_widget.y, album_widget.w,
                               track->album, album_widget.color,
                               track->album_version, UI_COLOR_INACTIVE,
                               s_marquee_start_us, marquee_now_us);
    }
    
    // 3. Исполнитель трека
    if (track->artist[0]) {
        ui_common_draw_marquee(artists_widget.x, artists_widget.y,
                               artists_widget.w,
                               track->artist, artists_widget.color,
                               NULL, 0,
                               s_marquee_start_us, marquee_now_us);
    }

    if (strcmp(player_snapshot.track_id, track->id) == 0) {
        bottom_status = audio_player_bottom_status(player_snapshot.state);

        if (player_snapshot.duration_ms > 0) {
            draw_progress_time(&progress_time_widget, &player_snapshot);
            draw_progress_fill(&progress_bar_widget, &player_snapshot,
                               &cache_status, track->id);
        }
    }
    
    // 5. Жанр
    if (track->genre[0]) {
        text_render_clipped(metadata_widget.x, metadata_widget.y,
                            track->genre, metadata_widget.color,
                            metadata_widget.w);
    }

    {
        if (heart_available) {
            u32 color = track_like_is_on(track->id)
                            ? like_widget.color : UI_COLOR_INACTIVE;
            ui_icon_atlas_draw("in_heart", (int)heart_bounds.x,
                                (int)heart_bounds.y, color);
        }
        if (ym_lyrics_enabled()) {
            int lyr_synced = 0;
            YmLyricsStatus lyr_st = ym_lyrics_get_status(track->id, &lyr_synced);
            const char *lyr_tag = NULL;
            u32 lyr_col = UI_COLOR_INACTIVE;
            if (s_lyrics_open) {
                lyr_tag = "X: LRC";
                lyr_col = UI_COLOR_ACCENT;
            } else if (lyr_st == YM_LYRICS_READY) {
                lyr_tag = lyr_synced ? "X: LRC" : "X: TXT";
                lyr_col = UI_COLOR_ACCENT;
            } else if (lyr_st == YM_LYRICS_LOADING) {
                lyr_tag = "X: ...";
                lyr_col = UI_COLOR_INACTIVE;
            } else {
                lyr_tag = "X: TXT";
                lyr_col = UI_COLOR_INACTIVE;
            }
            if (lyr_tag) {
                ui_draw_text(like_widget.x + 28.0f, like_widget.y, lyr_tag, lyr_col);
            }
        }
    }

    if (s_lyrics_open) {
        np_lyrics_draw_panel(&player_snapshot, track);
    }

    if (strcmp(player_snapshot.track_id, track->id) == 0) {
        draw_now_playing_format(&bottom_mp3_widget, &bottom_bitrate_widget,
                                 &bottom_sample_rate_widget, &player_snapshot);
    }
    PlaybackQueueInfo queue_info;
    int shuffle_width, shuffle_height;
    if (playback_queue_get_info(&queue_info) == 0 &&
        queue_info.order_mode == PLAYBACK_ORDER_SHUFFLE &&
        ui_icon_atlas_get_size("in_shuf", &shuffle_width, &shuffle_height) == 0) {
        ui_icon_atlas_draw("in_shuf",
            (int)shuffle_widget.x + ((int)shuffle_widget.w - shuffle_width) / 2,
            (int)shuffle_widget.y + ((int)shuffle_widget.h - shuffle_height) / 2,
            shuffle_widget.color);
    }
    text_set_shadow(0);
    draw_now_playing_bottom_bar(&bottom_status_widget, bottom_status);
    ui_draw_set_alpha(255);

    if (carousel_is_open()) {
        carousel_render(state);
    }

}
