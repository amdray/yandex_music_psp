#ifndef YM_UI_SCREEN_LYUDSKOE_H
#define YM_UI_SCREEN_LYUDSKOE_H

#include "app/app_state.h"
#include "hal/hal_input.h"

void ui_screen_lyudskoe_on_enter(AppState *state);
void ui_screen_lyudskoe_on_exit(AppState *state);
void ui_screen_lyudskoe_update(AppState *state);
void ui_screen_lyudskoe_handle_input(AppState *state, const InputState *input);
void ui_screen_lyudskoe_render(const AppState *state);

#endif /* YM_UI_SCREEN_LYUDSKOE_H */
