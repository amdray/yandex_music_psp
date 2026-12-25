#ifndef YM_UI_SCREEN_WAVES_H
#define YM_UI_SCREEN_WAVES_H

#include "app/app_state.h"
#include "hal/hal_input.h"

void ui_screen_waves_init(void);
void ui_screen_waves_on_enter(AppState *state);
void ui_screen_waves_on_exit(AppState *state);
void ui_screen_waves_update(AppState *state);
void ui_screen_waves_handle_input(AppState *state, const InputState *input);
void ui_screen_waves_render(const AppState *state);

/* Toggle a wave seed in persistent favorites (config/fav_waves.cfg).
 * Returns 1 if now pinned, 0 if removed. */
int  ui_screen_waves_toggle_favorite(const char *seed, const char *title);
int  ui_screen_waves_is_favorite(const char *seed);

#endif /* YM_UI_SCREEN_WAVES_H */
