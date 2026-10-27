#include "audio_visual.h"

#include <stdlib.h>

#include "esp_timer.h"
#include "ui_intent.h"

/* 三个一阶低通形成低/中低/中高/高四个离线包络；无 FFT、无 LVGL 调用。 */
static float s_lp0, s_lp1, s_lp2;
static int64_t s_last_bands_us;
static int64_t s_last_tone_us;

static int level_from_acc(uint64_t acc, size_t count, int scale)
{
    if (count == 0) return 0;
    int level = (int)(acc / count) * 100 / scale;
    if (level > 100) level = 100;
    return level < 0 ? 0 : level;
}

void audio_visual_airplay_feed(const int16_t *pcm, size_t stereo_frames)
{
    if (pcm == NULL || stereo_frames == 0) return;
    uint64_t band_acc[4] = {0};
    uint64_t out_acc = 0;
    for (size_t i = 0; i < stereo_frames; i++) {
        float x = (float)((int)pcm[2 * i] + (int)pcm[2 * i + 1]) * 0.5f;
        s_lp0 += 0.035f * (x - s_lp0);
        s_lp1 += 0.16f * (x - s_lp1);
        s_lp2 += 0.52f * (x - s_lp2);
        float b0 = s_lp0;
        float b1 = s_lp1 - s_lp0;
        float b2 = s_lp2 - s_lp1;
        float b3 = x - s_lp2;
        band_acc[0] += (uint32_t)abs((int)b0);
        band_acc[1] += (uint32_t)abs((int)b1);
        band_acc[2] += (uint32_t)abs((int)b2);
        band_acc[3] += (uint32_t)abs((int)b3);
        out_acc += (uint32_t)abs((int)x);
    }

    int64_t now = esp_timer_get_time();
    if (now - s_last_bands_us < 66000) return;   /* 15fps，优先保住手势和 SPI 带宽 */
    s_last_bands_us = now;
    int packed = 0;
    const int scales[4] = { 2400, 1800, 1400, 1000 };
    for (int i = 0; i < 4; i++) {
        int v = level_from_acc(band_acc[i], stereo_frames, scales[i]);
        packed |= (v & 0xFF) << (i * 8);
    }
    int output = level_from_acc(out_acc, stereo_frames, 3000);
    ui_post_evt2(UI_EVT_MUSIC_PCM, packed, output, NULL);
}

void audio_visual_tone_feed(const int16_t *pcm, size_t stereo_frames)
{
    if (pcm == NULL || stereo_frames == 0) return;
    int64_t now = esp_timer_get_time();
    if (now - s_last_tone_us < 30000) return;
    s_last_tone_us = now;
    uint64_t acc = 0;
    for (size_t i = 0; i < stereo_frames; i++) {
        acc += (uint32_t)abs((int)pcm[2 * i]);
    }
    ui_post_evt(UI_EVT_OUTPUT_RMS, level_from_acc(acc, stereo_frames, 5000), NULL);
}
