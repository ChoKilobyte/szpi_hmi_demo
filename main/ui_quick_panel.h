#pragma once

/* ui_quick_panel —— 全局亮度/音量快捷面板，建在 layer_top 上。 */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void ui_quick_panel_init(void);
void ui_quick_panel_open(void);
void ui_quick_panel_open_volume(void);
void ui_quick_panel_close(void);
bool ui_quick_panel_is_visible(void);

/* 路由器状态经 UI 事件回到 LVGL 线程后，在这里同步面板缓存。 */
void ui_quick_panel_set_brightness(int value);
void ui_quick_panel_set_volume(int value);

#ifdef __cplusplus
}
#endif
