#pragma once

/* ui_page_music —— 音乐页：AirPlay/本地 Tab + 正方形封面 + 曲名 + 只读进度条 + ⏮⏯⏭ + 音量滑条（§4.3） */

#include <stdbool.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_page_music_create(lv_obj_t *parent);

void ui_page_music_set_playing(bool playing);  // 播放/暂停（图标 + 进度条自动前进）
void ui_page_music_next_track(void);           // 下一首（曲名横向滑动动画）
void ui_page_music_prev_track(void);           // 上一首；本地演示里 >3s 先回本曲开头
void ui_page_music_set_volume(int vol);        // 音量单一数据源的 UI 订阅端

/* AirPlay 会话：来源行改为「已连接」，会话结束回到「iPhone 投放」 */
void ui_page_music_set_airplay(bool active);
/* 远端元数据：曲名覆盖假曲目（"曲名 - 艺术家"），进度条按真实时长/位置走 */
void ui_page_music_set_meta(const char *text);
/* 真实进度校正：pos/dur 秒；dur<=0 时只更新位置（沿用上一次时长） */
void ui_page_music_set_progress(int pos_sec, int dur_sec);
/* 封面：传入已解码的 lv_img_dsc_t*（NULL = 清除封面回占位图）。
 * 由 LVGL 任务调用，接管指针所有权（旧图在这里释放）。 */
void ui_page_music_set_artwork(void *img_dsc);

#ifdef __cplusplus
}
#endif
