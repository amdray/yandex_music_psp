#ifndef YM_UI_SCREEN_DOWNLOADS_H
#define YM_UI_SCREEN_DOWNLOADS_H

#include "app/app_state.h"
#include "hal/hal_input.h"

void ui_screen_downloads_on_enter(AppState *state);
void ui_screen_downloads_on_exit(AppState *state);
void ui_screen_downloads_update(AppState *state);
void ui_screen_downloads_handle_input(AppState *state, const InputState *input);
void ui_screen_downloads_render(const AppState *state);

#endif /* YM_UI_SCREEN_DOWNLOADS_H */
