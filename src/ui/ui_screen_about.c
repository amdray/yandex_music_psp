/* Authors / Credits screen in Settings. */
#include "ui/ui_screen_about.h"

#include <stdio.h>

#include "fonts/text.h"
#include "services/locale.h"
#include "ui/ui_common.h"
#include "ui/ui_draw.h"
#include "ui/ui_icon_atlas.h"

#define ABOUT_CARD_X      16.0f
#define ABOUT_CARD_W     448.0f
#define ABOUT_CARD_H      62.0f
#define ABOUT_BAR_W        4.0f
#define ABOUT_PAD_X       14.0f
#define ABOUT_LINK_COLOR  0xFF969696u

static void draw_author_card(float y, u32 bar_color, int with_star,
                             const char *name, const char *repo_url)
{
    float tx = ABOUT_CARD_X + ABOUT_BAR_W + ABOUT_PAD_X;
    float name_x = tx;

    ui_draw_rect(ABOUT_CARD_X, y, ABOUT_CARD_W, ABOUT_CARD_H, UI_COLOR_PANEL);
    ui_draw_rect(ABOUT_CARD_X, y, ABOUT_BAR_W, ABOUT_CARD_H, bar_color);

    if (with_star) {
        int iw = 0, ih = 0;
        if (ui_icon_atlas_get_size("in_lyud", &iw, &ih) == 0) {
            int iy = (int)(y + 12.0f + (16.0f - (float)ih) * 0.5f);
            ui_icon_atlas_draw("in_lyud", (int)tx, iy, UI_COLOR_ACCENT);
            name_x = tx + (float)iw + 6.0f;
        }
    }

    text_render_font(TEXT_FONT_UI16, name_x, y + 12.0f, name, UI_COLOR_PRIMARY);
    ui_draw_text(tx, y + 38.0f, repo_url, ABOUT_LINK_COLOR);
}

void ui_screen_about_render(const AppState *state)
{
    char build_line[96];

    (void)state;
    ui_draw_clear(UI_COLOR_BACKGROUND);
    ui_common_draw_header(locale_get(LOCALE_SCREEN_ABOUT));

    draw_author_card(58.0f, UI_COLOR_ACCENT, 1,
                     "Tsifrokayf",
                     "github.com/Tsifrokayf/YandexMusic-Lyudskoe");

    draw_author_card(134.0f, UI_COLOR_ACTIVE, 0,
                     "amdray",
                     "github.com/amdray/yandex_music_psp");

    ui_draw_rect(ABOUT_CARD_X, 214.0f, ABOUT_CARD_W, 1.0f, UI_COLOR_INACTIVE);
    snprintf(build_line, sizeof(build_line), "Yandex Music PSP  |  %s", __DATE__);
    ui_draw_text(ABOUT_CARD_X, 224.0f, build_line, ABOUT_LINK_COLOR);
}
