#pragma once

/* ui_page_device —— v3 2×2 纯图标大卡片，颜色/勾形脉冲表示真实回执。 */

#include <stdbool.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_page_device_create(lv_obj_t *parent);
void ui_page_device_show_spin(int dev_id);
void ui_page_device_ack(int dev_id);
void ui_page_device_set_online(bool online);

#ifdef __cplusplus
}
#endif
