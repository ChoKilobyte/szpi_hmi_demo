#pragma once

/* ui_status_bar —— 全局状态栏（§4.0）：Wi-Fi 图标 + 身份 + 时间 + 音量 + 2px 状态底线 */

#include "lvgl.h"
#include "ui_intent.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_status_bar_create(lv_obj_t *parent);

/* 状态底线换色（待机深灰/聆听绿/思考琥珀/说话白/告警红；IDLE 且放音乐=紫） */
void ui_status_bar_set_state(ui_state_t s);
void ui_status_bar_set_music_playing(bool playing);

void ui_status_bar_set_volume(int vol);   // 0..100
void ui_status_bar_set_identity(int id);  // 0爸爸 1妈妈 2访客

/* 网络图标：拿到 IP 显示白色 Wi-Fi，否则灰色（wifi_net 状态经路由器投递） */
void ui_status_bar_set_net(bool online);

/* AirPlay 会话：音乐页播放态同步（状态色变紫） */
void ui_status_bar_set_airplay(bool active);

const char *ui_identity_name(int id);

#ifdef __cplusplus
}
#endif
