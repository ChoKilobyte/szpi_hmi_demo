#pragma once

/* ui_page_device —— v3 2×2 纯图标大卡片，颜色/勾形脉冲表示真实回执。 */

#include <stdbool.h>
#include "lvgl.h"
#include "home_model.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_page_device_create(lv_obj_t *parent);
void ui_page_device_show_spin(int dev_id);
void ui_page_device_ack(int dev_id);
void ui_page_device_set_online(bool online);
/* 仅 LVGL 线程：把首页真实设备快照同步到旧设备页，避免隐藏页保存另一套 power。 */
void ui_page_device_apply_snapshot(const home_snapshot_t *snap);

#ifdef __cplusplus
}
#endif
