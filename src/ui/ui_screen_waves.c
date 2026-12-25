/* «Волны» (Waves) screen:
 * 3 tabs switched with L / R:
 *   0: Для вас   (My Wave + live Rotor dashboard stations + moods/activities/epochs)
 *   1: Жанры     (Popular Yandex Rotor genre waves)
 *   2: Избранные (Pinned favorite waves persisted in config/fav_waves.cfg)
 *
 * X = start wave, Triangle = pin/unpin favorite wave.
 */
#include "ui/ui_screen_waves.h"

#include <pspctrl.h>
#include <pspkernel.h>
#include <pspthreadman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/fs.h"
#include "core/logger.h"
#include "fonts/text.h"
#include "services/locale.h"
#include "services/net_tls.h"
#include "services/token_loader.h"
#include "services/wave.h"
#include "services/ym_api_discover.h"
#include "ui/ui_common.h"
#include "ui/ui_draw.h"
#include "ui/ui_screens.h"

#define WAVES_TAB_COUNT 3
#define WAVES_VISIBLE   7
#define WAVES_FAV_MAX   32
#define WAVES_FAV_PATH  "config/fav_waves.cfg"

typedef struct WavePreset {
    const char *seed;
    const char *ru;
    const char *en;
} WavePreset;

static const WavePreset kMoodPresets[] = {
    { "user:onyourwave",   "Моя волна",           "My Wave" },
    { "mood:energetic",    "Бодрое настроение",   "Energetic mood" },
    { "mood:happy",        "Весёлое настроение",  "Happy mood" },
    { "mood:calm",         "Спокойное настроение","Calm mood" },
    { "mood:sad",          "Грустное настроение", "Sad mood" },
    { "mood:romantic",     "Романтичное",         "Romantic" },
    { "activity:driving",  "В дороге",            "Driving" },
    { "activity:workout",  "Тренировка",          "Workout" },
    { "activity:work",     "Работа и фокус",      "Work & Focus" },
    { "activity:wake-up",  "Просыпаюсь",          "Waking up" },
    { "activity:fall-asleep", "Засыпаю",          "Falling asleep" },
    { "epoch:twenties",    "Новое (2020-е)",      "2020s" },
    { "epoch:tens",        "2010-е",              "2010s" },
    { "epoch:noughties",   "2000-е",              "2000s" },
    { "epoch:nineties",    "90-е",                "90s" },
};

static const WavePreset kGenrePresets[] = {
    { "genre:rusrap",      "Русский рэп",         "Russian Rap" },
    { "genre:rap",         "Рэп и хип-хоп",       "Rap & Hip-Hop" },
    { "genre:rock",        "Рок",                 "Rock" },
    { "genre:rusrock",     "Русский рок",         "Russian Rock" },
    { "genre:pop",         "Поп",                 "Pop" },
    { "genre:ruspop",      "Русский поп",         "Russian Pop" },
    { "genre:electronics", "Электроника",         "Electronic" },
    { "genre:metal",       "Метал",               "Metal" },
    { "genre:alternative", "Альтернатива",        "Alternative" },
    { "genre:indie",       "Инди",                "Indie" },
    { "genre:dance",       "Танцевальная",        "Dance" },
    { "genre:rnb",         "R&B и соул",          "R&B & Soul" },
    { "genre:jazz",        "Джаз",                "Jazz" },
    { "genre:classical",   "Классика",            "Classical" },
    { "genre:shanson",     "Шансон",              "Chanson" },
    { "genre:soundtrack",  "Саундтреки",          "Soundtracks" },
};

#define PRESET_COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

typedef struct FavWaveEntry {
    char seed[64];
    char title[96];
} FavWaveEntry;

static FavWaveEntry s_favs[WAVES_FAV_MAX];
static int s_fav_count = 0;
static int s_favs_loaded = 0;

static YmDiscoverStation s_dash[YM_DISCOVER_STATIONS_MAX];
static int s_dash_count = 0;
static int s_dash_state = 0; /* 0=idle, 1=loading, 2=done */

static int s_tab = 0;
static int s_selected[WAVES_TAB_COUNT];
static int s_scroll[WAVES_TAB_COUNT];

static SceUID s_tid = -1;
static volatile int s_cancel = 0;
static char s_token[256];

static void favs_load(void)
{
    char buf[4096];
    SceUID fd;
    int got;
    char *line;

    if (s_favs_loaded) return;
    s_favs_loaded = 1;
    s_fav_count = 0;

    fd = fs_open(WAVES_FAV_PATH, PSP_O_RDONLY, 0777);
    if (fd < 0) return;
    got = fs_read(fd, buf, sizeof(buf) - 1);
    fs_close(fd);
    if (got <= 0) return;
    buf[got] = '\0';

    line = buf;
    while (line && *line && s_fav_count < WAVES_FAV_MAX) {
        char *nl = strchr(line, '\n');
        char *tab;
        if (nl) *nl++ = '\0';
        {
            size_t ln = strlen(line);
            while (ln > 0 && (line[ln - 1] == '\r' || line[ln - 1] == ' ')) {
                line[--ln] = '\0';
            }
        }
        tab = strchr(line, '\t');
        if (tab && tab > line && tab[1]) {
            *tab++ = '\0';
            snprintf(s_favs[s_fav_count].seed, sizeof(s_favs[s_fav_count].seed),
                     "%s", line);
            snprintf(s_favs[s_fav_count].title, sizeof(s_favs[s_fav_count].title),
                     "%s", tab);
            s_fav_count++;
        }
        line = nl;
    }
    logLine("waves: loaded %d favorite waves\n", s_fav_count);
}

static void favs_save(void)
{
    char *buf = (char *)malloc(4096);
    int used = 0;
    int i;

    if (!buf) return;
    for (i = 0; i < s_fav_count; i++) {
        int n = snprintf(buf + used, 4096u - (size_t)used, "%s\t%s\n",
                         s_favs[i].seed, s_favs[i].title);
        if (n <= 0 || used + n >= 4096) break;
        used += n;
    }
    if (fs_ensure_dir(WAVES_FAV_PATH) == 0) {
        fs_write_atomic(WAVES_FAV_PATH, buf, (size_t)used);
    }
    free(buf);
}

int ui_screen_waves_is_favorite(const char *seed)
{
    int i;
    favs_load();
    if (!seed || !seed[0]) return 0;
    for (i = 0; i < s_fav_count; i++) {
        if (strcmp(s_favs[i].seed, seed) == 0) return 1;
    }
    return 0;
}

int ui_screen_waves_toggle_favorite(const char *seed, const char *title)
{
    int i;
    favs_load();
    if (!seed || !seed[0]) return 0;
    for (i = 0; i < s_fav_count; i++) {
        if (strcmp(s_favs[i].seed, seed) == 0) {
            if (i + 1 < s_fav_count) {
                memmove(&s_favs[i], &s_favs[i + 1],
                        (size_t)(s_fav_count - i - 1) * sizeof(FavWaveEntry));
            }
            s_fav_count--;
            if (s_selected[2] >= s_fav_count && s_selected[2] > 0) {
                s_selected[2] = s_fav_count - 1;
            }
            favs_save();
            logLine("waves: removed favorite '%s'\n", seed);
            return 0;
        }
    }
    if (s_fav_count < WAVES_FAV_MAX) {
        snprintf(s_favs[s_fav_count].seed, sizeof(s_favs[s_fav_count].seed),
                 "%s", seed);
        snprintf(s_favs[s_fav_count].title, sizeof(s_favs[s_fav_count].title),
                 "%s", (title && title[0]) ? title : seed);
        s_fav_count++;
        favs_save();
        logLine("waves: added favorite '%s'\n", seed);
        return 1;
    }
    return 0;
}

static int waves_dash_worker(SceSize args, void *argp)
{
    YmApiContext ctx;
    YmDiscoverStation tmp[YM_DISCOVER_STATIONS_MAX];
    int n, i, out_n = 0;

    (void)args;
    (void)argp;
    net_tls_cancel_bind(&s_cancel);
    ctx.oauth_token = s_token;
    ctx.timeout_ms = 0;
    n = ym_api_discover_stations(&ctx, tmp, YM_DISCOVER_STATIONS_MAX);
    if (n > 0) {
        for (i = 0; i < n && out_n < YM_DISCOVER_STATIONS_MAX; i++) {
            /* Skip duplicate default user:onyourwave (already pinned at row 0). */
            if (strcmp(tmp[i].seed, "user:onyourwave") == 0) continue;
            s_dash[out_n++] = tmp[i];
        }
        s_dash_count = out_n;
    }
    s_dash_state = 2;
    memset(s_token, 0, sizeof(s_token));
    net_tls_cancel_unbind();
    return 0;
}

static void waves_reap(int join)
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
        s_cancel = 1;
        if (sceKernelWaitThreadEnd(s_tid, &timeout_us) == 0) {
            sceKernelDeleteThread(s_tid);
            s_tid = -1;
        }
    }
}

void ui_screen_waves_init(void)
{
    favs_load();
}

void ui_screen_waves_on_enter(AppState *state)
{
    (void)state;
    favs_load();
    if (s_dash_state == 0 && s_tid < 0 &&
        token_loader_read(s_token, sizeof(s_token)) == 0) {
        s_cancel = 0;
        s_dash_state = 1;
        s_tid = sceKernelCreateThread("ym_waves_dash", waves_dash_worker,
                                      0x1A, 48 * 1024, 0, NULL);
        if (s_tid < 0 || sceKernelStartThread(s_tid, 0, NULL) < 0) {
            if (s_tid >= 0) sceKernelDeleteThread(s_tid);
            s_tid = -1;
            memset(s_token, 0, sizeof(s_token));
            s_dash_state = 2;
        }
    }
}

void ui_screen_waves_on_exit(AppState *state)
{
    (void)state;
    waves_reap(1);
}

void ui_screen_waves_update(AppState *state)
{
    (void)state;
    waves_reap(0);
}

static int waves_tab_count(int tab)
{
    if (tab == 0) return 1 + s_dash_count + (PRESET_COUNT(kMoodPresets) - 1);
    if (tab == 1) return PRESET_COUNT(kGenrePresets);
    return s_fav_count;
}

static void waves_get_item(int tab, int index, const char **out_seed, const char **out_title)
{
    int is_ru = (locale_get_current_lang() == LOCALE_LANG_RU);
    *out_seed = "";
    *out_title = "";

    if (tab == 0) {
        if (index == 0) {
            *out_seed = kMoodPresets[0].seed;
            *out_title = is_ru ? kMoodPresets[0].ru : kMoodPresets[0].en;
        } else if (index <= s_dash_count) {
            *out_seed = s_dash[index - 1].seed;
            *out_title = s_dash[index - 1].name;
        } else {
            int p = index - s_dash_count;
            if (p >= 1 && p < PRESET_COUNT(kMoodPresets)) {
                *out_seed = kMoodPresets[p].seed;
                *out_title = is_ru ? kMoodPresets[p].ru : kMoodPresets[p].en;
            }
        }
    } else if (tab == 1) {
        if (index >= 0 && index < PRESET_COUNT(kGenrePresets)) {
            *out_seed = kGenrePresets[index].seed;
            *out_title = is_ru ? kGenrePresets[index].ru : kGenrePresets[index].en;
        }
    } else if (tab == 2) {
        if (index >= 0 && index < s_fav_count) {
            *out_seed = s_favs[index].seed;
            *out_title = s_favs[index].title;
        }
    }
}

void ui_screen_waves_handle_input(AppState *state, const InputState *input)
{
    int count;

    if (input->pressed & PSP_CTRL_LTRIGGER) {
        s_tab = (s_tab + WAVES_TAB_COUNT - 1) % WAVES_TAB_COUNT;
        return;
    }
    if (input->pressed & PSP_CTRL_RTRIGGER) {
        s_tab = (s_tab + 1) % WAVES_TAB_COUNT;
        return;
    }

    count = waves_tab_count(s_tab);
    if (s_selected[s_tab] >= count && count > 0) s_selected[s_tab] = count - 1;
    if (s_selected[s_tab] < 0) s_selected[s_tab] = 0;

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
            if (s_selected[s_tab] >= s_scroll[s_tab] + WAVES_VISIBLE) {
                s_scroll[s_tab] = s_selected[s_tab] - WAVES_VISIBLE + 1;
            }
        }
    }
    if ((input->pressed & PSP_CTRL_TRIANGLE) && count > 0) {
        const char *seed = NULL;
        const char *title = NULL;
        waves_get_item(s_tab, s_selected[s_tab], &seed, &title);
        if (seed && seed[0]) {
            ui_screen_waves_toggle_favorite(seed, title);
        }
        return;
    }
    if ((input->pressed & PSP_CTRL_CROSS) && count > 0) {
        const char *seed = NULL;
        const char *title = NULL;
        WaveRequestParams params;

        waves_get_item(s_tab, s_selected[s_tab], &seed, &title);
        if (!seed || !seed[0]) return;
        memset(&params, 0, sizeof(params));
        if (strcmp(seed, "user:onyourwave") != 0) {
            snprintf(params.seeds[0], sizeof(params.seeds[0]), "%s", seed);
            params.seed_count = 1;
            params.include_wave_model = 1;
        }
        logLine("waves: start seed='%s' title='%.32s'\n", seed, title ? title : "");
        ui_screens_start_wave(state, &params);
    }
}

void ui_screen_waves_render(const AppState *state)
{
    static const LocaleKey kTabKeys[WAVES_TAB_COUNT] = {
        LOCALE_TAB_FOR_YOU,
        LOCALE_TAB_GENRES,
        LOCALE_TAB_FAV_WAVES
    };
    float tx = 16.0f;
    int t, i, start, end, count;
    int wave_pending = ui_screens_nav_matches(UI_NAV_WAVE, SCREEN_NOW_PLAYING);

    (void)state;
    ui_draw_clear(UI_COLOR_BACKGROUND);
    ui_common_draw_header(locale_get(LOCALE_SCREEN_WAVES));

    for (t = 0; t < WAVES_TAB_COUNT; t++) {
        const char *lbl = locale_get(kTabKeys[t]);
        float lw = text_measure_width(lbl);
        u32 col = (t == s_tab) ? UI_COLOR_PRIMARY : UI_COLOR_INACTIVE;
        ui_draw_text(tx, 43.0f, lbl, col);
        if (t == s_tab) {
            ui_draw_rect(tx, 58.0f, lw, 2.0f, UI_COLOR_ACCENT);
        }
        tx += lw + 16.0f;
    }

    count = waves_tab_count(s_tab);
    if (count == 0) {
        ui_draw_text(16.0f, 76.0f,
                     locale_get(LOCALE_WAVES_FAV_EMPTY), UI_COLOR_ACTIVE);
        return;
    }

    start = s_scroll[s_tab];
    if (start > count - WAVES_VISIBLE) start = count - WAVES_VISIBLE;
    if (start < 0) start = 0;
    end = start + WAVES_VISIBLE;
    if (end > count) end = count;

    for (i = start; i < end; i++) {
        float y = 70.0f + (float)(i - start) * 26.0f;
        const char *seed = NULL;
        const char *title = NULL;
        int is_sel = (i == s_selected[s_tab]);
        int is_fav;
        u32 col;
        char row_text[128];

        waves_get_item(s_tab, i, &seed, &title);
        is_fav = ui_screen_waves_is_favorite(seed);
        col = is_sel ? (wave_pending ? ui_common_pulse_color() : UI_COLOR_PRIMARY)
                     : UI_COLOR_ACTIVE;

        if (is_sel) {
            ui_draw_rect(16.0f, y - 2.0f, 5.0f, 18.0f, UI_COLOR_ACCENT);
        }
        snprintf(row_text, sizeof(row_text), "%s%s",
                 is_fav ? "* " : "", title ? title : "");
        text_render_clipped_font(TEXT_FONT_UI16, 28.0f, y, row_text, col, 436.0f);
    }

    ui_draw_text(16.0f, 254.0f, locale_get(LOCALE_WAVES_HINT), UI_COLOR_INACTIVE);
}
