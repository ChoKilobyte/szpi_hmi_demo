#pragma once

/* ui_status_arc —— layer_top 底缘语音状态条，不占用页面内容区。 */

#include <stdbool.h>
#include "lvgl.h"
#include "ui_intent.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_status_arc_create(void);
void ui_status_arc_set_visible(bool visible);
void ui_status_arc_set_state(ui_state_t state);
void ui_status_arc_set_levels(int mic_rms, int output_rms);
void ui_status_arc_set_online(bool online);
void ui_status_arc_set_display_off(bool off);

#ifdef __cplusplus
}
#endif
