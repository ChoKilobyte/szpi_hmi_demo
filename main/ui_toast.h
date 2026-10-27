#pragma once

/* ui_toast —— 底部浮出 2s 自消的轻反馈浮层（§4.0） */

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_toast_init(void);                 // 建在 lv_layer_top() 上，初始隐藏
void ui_toast_show(const char *text);

#ifdef __cplusplus
}
#endif
