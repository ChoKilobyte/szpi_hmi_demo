#pragma once

/* ui_page_settings —— 设置页：音量(真实调 ES8311) / 亮度(真实调 LEDC) / 身份 / 关于（§4.5） */

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_page_settings_create(lv_obj_t *parent);

void ui_page_settings_set_volume(int vol);   // 音量单一数据源同步端
void ui_page_settings_set_identity(int id);  // 身份按钮高亮同步
/* Wi-Fi 行 + 关于页 IP：online=是否拿到 IP，info="SSID|IP"（离线时传空串） */
void ui_page_settings_set_net(bool online, const char *info);
/* 自动旋转开关状态同步（不触发回投意图） */
void ui_page_settings_set_auto_rotate(bool on);
/* 「已校准/未校准」提示同步 */
void ui_page_settings_set_orient_calibrated(bool calibrated);

#ifdef __cplusplus
}
#endif
