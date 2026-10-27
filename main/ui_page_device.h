#pragma once

/* ui_page_device —— 设备页：客厅灯/空调/窗帘开关（模拟回执）+ 传感器汇总行（§4.4） */

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_page_device_create(lv_obj_t *parent);

/* 点[切换]后：开关变菊花（等待回执） */
void ui_page_device_show_spin(int dev_id);

/* 模拟回执到达：菊花消失，开关翻转，Toast 由路由器发 */
void ui_page_device_ack(int dev_id);

#ifdef __cplusplus
}
#endif
