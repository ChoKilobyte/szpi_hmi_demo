#pragma once

/* ui_mascot —— 主页看板娘（112×112 JPEG，嵌入 Flash，启动时解码一次）
 *
 * 角色图由用户提供（蓝发 Q 版女仆），用 esp_jpeg 解成 RGB565 放 PSRAM，
 * LVGL 侧只创建一个 lv_img；状态色由背后的光晕/圆环承担，JPEG 本身不染色。
 * 状态机接口（UI_EVT_STATE / MUSIC_PLAYING / RMS）与上一版一致。
 */

#include "lvgl.h"
#include "ui_intent.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 启动时调用一次：解码 main/assets/mascot_112.jpg 到 PSRAM。
 * 不创建 LVGL 对象，可在 lvgl_port_lock 之外调用；失败时主页显示占位图标。 */
esp_err_t ui_mascot_asset_init(void);

/* 创建一个 128×128 透明根容器（112px 圆形头像 + 光晕/圆环），返回根对象。 */
lv_obj_t *ui_mascot_create(lv_obj_t *parent);

/* 状态机输入：对话状态优先于音乐；IDLE 且音乐播放时显示 MUSIC 形态。 */
void ui_mascot_set_state(ui_state_t state);
void ui_mascot_set_music(bool playing);
void ui_mascot_set_rms(int rms);   // 0..100，聆听时光晕跟随

#ifdef __cplusplus
}
#endif
