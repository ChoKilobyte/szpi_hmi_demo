#pragma once

/* ui_page_home —— v3 小安页：144px 矢量脸、短句与 7 条真实 RMS 波形。 */

#include <stdbool.h>
#include "lvgl.h"
#include "ui_intent.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_page_home_create(lv_obj_t *parent);
void ui_page_home_set_state(ui_state_t state);
void ui_page_home_set_music(bool playing);
void ui_page_home_set_rms(int rms);
void ui_page_home_set_output_rms(int rms);
void ui_page_home_set_emotion(const char *emotion);
void ui_page_home_set_online(bool online);
void ui_page_home_set_subtitle(const char *text);

#ifdef __cplusplus
}
#endif
