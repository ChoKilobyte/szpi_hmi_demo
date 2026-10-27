#pragma once

/* ui_screensaver —— 待机 30s 的独立时钟层，不占三页导航页号。 */

#include "lvgl.h"
#include "ui_intent.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_screensaver_create(void);
void ui_screensaver_activity(void);
void ui_screensaver_set_state(ui_state_t state);

#ifdef __cplusplus
}
#endif
