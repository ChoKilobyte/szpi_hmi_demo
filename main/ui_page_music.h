#pragma once

/* ui_page_music —— v3 封面中心音乐页：PSRAM 封面、取色渐变、PCM 频谱和 DACP 热区。 */

#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"
#include "ui_intent.h"

#ifdef __cplusplus
extern "C" {
#endif

/* main 的后台解码任务一次填好图像与代表色，LVGL 任务接管整块所有权。 */
typedef struct {
    lv_img_dsc_t img;
    uint32_t palette[3];       /* 0xRRGGBB，已限亮度/饱和度 */
} ui_artwork_t;

void ui_page_music_create(lv_obj_t *parent);
void ui_page_music_set_playing(bool playing);
void ui_page_music_next_track(void);
void ui_page_music_prev_track(void);
void ui_page_music_set_volume(int vol);
void ui_page_music_set_airplay(bool active);
void ui_page_music_set_meta(const char *text);
void ui_page_music_set_progress(int pos_sec, int dur_sec);
void ui_page_music_set_artwork(void *artwork);
void ui_page_music_release_artwork(void *artwork);
void ui_page_music_set_state(ui_state_t state);
void ui_page_music_set_rms(int rms);
void ui_page_music_set_output_rms(int rms);
void ui_page_music_set_pcm(int packed_bands, int output_rms);
void ui_page_music_set_display_off(bool off);
/* 翻页、屏保和告警层变化后，按真实可见性停启两组动画定时器。 */
void ui_page_music_sync_visibility(void);

#ifdef __cplusplus
}
#endif
