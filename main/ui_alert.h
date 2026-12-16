#pragma once

/* ui_alert —— 全局告警弹窗：黑色遮罩 + 深色卡片，红色只留警告图标（§4.0） */

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_alert_init(void);   // 建在 lv_layer_top() 上，初始隐藏
void ui_alert_show(void);
void ui_alert_show_reason(const char *reason);  /* 真实 home/alert 原因，空则默认“烟雾报警” */
void ui_alert_hide(void);

#ifdef __cplusplus
}
#endif
