#pragma once

/*
 * ui_hd_home —— 青花瓷四页 320×240 UI（P0 自绘内核）
 *
 * 左 136×224 黑底 Hero（4px 白瓷包边）+ 右 160×116 四张横滑预览卡
 * + 160×100 状态区；轻触音乐/快捷/米家卡进入三张全屏自绘页。
 * 整屏画进 PSRAM 的 RGB565 帧缓冲，再作为一张 lv_img 交给 LVGL 的
 * flush/SPI 通道输出；只有脏区重新合成并 invalidate，避免 30fps 全屏重绘。
 *
 * 触摸走 LVGL 的 indev 事件（不另开 I2C 轮询，避免与 LVGL 抢 FT5x06）：
 *   Hero 轻触 / 长按 600ms / 双击，卡片区横滑跟手，CTA、状态卡整卡热区。
 *
 * 不改 audio_*.c / wifi_net.c / AirPlay 组件；通过 ui_intent 的事件出口
 * 与现有状态机单向同步。
 */

#include <stdbool.h>

#include "lvgl.h"
#include "ui_intent.h"
#include "home_model.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 建屏：青花瓷四页唯一像素入口。成功返回 true；失败时上报错误，不再回退旧 LVGL 三页。 */
bool ui_hd_home_create(lv_obj_t *parent);

/* 现有 ui_intent 总线的状态出口（全部可在 LVGL 任务内调用）。 */
void ui_hd_home_set_state(ui_state_t state);
void ui_hd_home_set_online(bool online);
void ui_hd_home_set_music_playing(bool playing);
void ui_hd_home_set_music_meta(const char *text);
void ui_hd_home_set_music_progress(int pos_sec, int dur_sec);
void ui_hd_home_set_airplay(bool active);
void ui_hd_home_set_volume(int percent);
void ui_hd_home_set_brightness(int percent);
void ui_hd_home_set_auto_brightness(bool on);
void ui_hd_home_set_rotation(int deg);
void ui_hd_home_set_auto_rotate(bool on);

/* 模型快照（LVGL 任务内复制展示字段；不持有 home_model 内部指针）。 */
void ui_hd_home_apply_snapshot(const home_snapshot_t *snap);

/* 瞬时失败覆盖（设备错误/语音失败），duration_ms=0 用默认 1.2s。 */
void ui_hd_home_set_failed(const char *reason, int duration_ms);
void ui_hd_home_set_levels(int mic_rms, int output_rms);
void ui_hd_home_set_emotion(const char *emotion);
void ui_hd_home_set_subtitle(const char *text);
/* 语音回复字幕：hold_ms 内保留（播放中可延长；文本-only 至少 4s）。 */
void ui_hd_home_set_subtitle_ms(const char *text, uint32_t hold_ms);
void ui_hd_home_set_display_off(bool off);

/* 语音/按键导航映射到四张卡片（0=问候 1=音乐 2=快捷 3=米家）。 */
void ui_hd_home_goto_card(int idx);

/* 当前页：0=首页 1=音乐 2=快捷 3=米家；供摇晃切歌等全局手势判断。 */
int ui_hd_home_current_page(void);

#ifdef __cplusplus
}
#endif
