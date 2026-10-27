#pragma once

/* ui_page_home —— 中轴竖排主屏：48 号单行时钟 → 日期 → 120px 看板娘；
 * 无传感器卡/按钮/右侧状态栏，点看板娘 = PTT（§4.1）。 */

#include "lvgl.h"
#include "ui_intent.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_page_home_create(lv_obj_t *parent);

/* 看板娘状态输入（UI_EVT_STATE / MUSIC_PLAYING / RMS 在 LVGL 任务内派发） */
void ui_page_home_set_state(ui_state_t state);
void ui_page_home_set_music(bool playing);
void ui_page_home_set_rms(int rms);

#ifdef __cplusplus
}
#endif
