#pragma once

/* audio_visual —— 从音频输出提取包络，只向 UI 队列投事件。
 * AirPlay 路径在音频任务里仅做降采样入队，浮点滤波由低优先级任务完成。 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* AirPlay：44.1kHz 立体声，计算 4 频段包络，15fps 限频投递。 */
void audio_visual_airplay_feed(const int16_t *pcm, size_t stereo_frames);
/* 本机提示音/TTS：16kHz 立体声，驱动说话嘴型与蓝色状态弧。 */
void audio_visual_tone_feed(const int16_t *pcm, size_t stereo_frames);

#ifdef __cplusplus
}
#endif
