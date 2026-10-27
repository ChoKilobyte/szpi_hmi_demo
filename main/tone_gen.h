#pragma once

/* tone_gen —— 正弦波合成提示音（16kHz 16bit，fade in/out 防爆音，经 ES8311 播放） */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TONE_DING = 0,   // 唤醒“叮”：440→880 上行双音
    TONE_DONG,       // 翻转静音“咚”：下行音
    TONE_CLICK,      // 触摸点击音：2kHz 30ms
    TONE_TTS,        // 假 TTS：一段合成旋律当播报
    TONE_SIREN,      // 警报：交替双音，循环直到 tone_stop()
} tone_id_t;

void tone_gen_init(void);            // 创建播放任务
void tone_play(tone_id_t id);        // 非阻塞，投命令即返回
void tone_stop(void);                // 停循环音（siren）
void tone_set_muted(bool muted);     // 翻转静音时：暂停出声且不开 PA

#ifdef __cplusplus
}
#endif
