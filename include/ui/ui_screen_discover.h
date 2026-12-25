#ifndef YM_UI_SCREEN_DISCOVER_H
#define YM_UI_SCREEN_DISCOVER_H

#include "app/app_state.h"
#include "hal/hal_input.h"

void ui_screen_discover_on_enter(AppState *state);
void ui_screen_discover_on_exit(AppState *state);
void ui_screen_discover_update(AppState *state);
void ui_screen_discover_handle_input(AppState *state, const InputState *input);
void ui_screen_discover_render(const AppState *state);

#endif /* YM_UI_SCREEN_DISCOVER_H */
