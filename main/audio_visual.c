#include "audio_visual.h"

#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "esp_timer.h"
#include "ui_intent.h"

/* 音频任务（audio_play, core 1, prio 9）里只做「每 4 个采样取 1 个」的抽取
 * 和入队；逐采样浮点 IIR 由 core 0 上的低优先级任务完成。原来 led_audio_feed
 * 在音频任务里对每个采样跑 3 个浮点低通，虽然 15fps 才投递一次，计算却是全
 * 采样的，白吃音频任务的 CPU 和 FPU 上下文。
 *
 * 抽取后采样率 11.025kHz。一阶低通系数按 alpha' = 1-(1-alpha)^4 换算，
 * 使四个频段的时间常数与原来的 44.1kHz 逐采样实现保持一致（高频段受奈奎
 * 斯特限制略有差异，对可视化无影响）。 */
#define AV_DECIM        4
#define AV_BLOCK_MAX    96 /* (FRAME_SAMPLES+1)/4 = 89 */
#define AV_QUEUE_DEPTH  4
#define AV_TASK_PRIO    1  /* 低于 LVGL(5) 和所有业务任务 */
#define AV_TASK_CORE    0  /* UI 核，和音频核分开 */

typedef struct {
    uint16_t n;
    int16_t mono[AV_BLOCK_MAX];
} av_block_t;

static QueueHandle_t s_q;
static bool s_task_init_done;
static bool s_task_created;

/* 三个一阶低通形成低/中低/中高/高四个离线包络；无 FFT、无 LVGL 调用。
 * 只在分析任务（或创建失败时的降级路径）里访问。 */
static float s_lp0, s_lp1, s_lp2;
static int64_t s_last_bands_us;
static int64_t s_last_tone_us;

/* 两次投递之间累加，避免 66ms 窗口内只统计最后一块。 */
static uint64_t s_band_acc[4];
static uint64_t s_out_acc;
static size_t s_acc_count;

static int level_from_acc(uint64_t acc, size_t count, int scale)
{
    if (count == 0) return 0;
    int level = (int)(acc / count) * 100 / scale;
    if (level > 100) level = 100;
    return level < 0 ? 0 : level;
}

/* 消费抽取后的单声道样本：IIR + 包络累加 + 15fps 限频投递。 */
static void av_process(const int16_t *mono, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        float x = (float)mono[i];
        s_lp0 += 0.1328f * (x - s_lp0);
        s_lp1 += 0.5021f * (x - s_lp1);
        s_lp2 += 0.9469f * (x - s_lp2);
        float b0 = s_lp0;
        float b1 = s_lp1 - s_lp0;
        float b2 = s_lp2 - s_lp1;
        float b3 = x - s_lp2;
        s_band_acc[0] += (uint32_t)abs((int)b0);
        s_band_acc[1] += (uint32_t)abs((int)b1);
        s_band_acc[2] += (uint32_t)abs((int)b2);
        s_band_acc[3] += (uint32_t)abs((int)b3);
        s_out_acc += (uint32_t)abs((int)x);
    }
    s_acc_count += n;

    int64_t now = esp_timer_get_time();
    if (now - s_last_bands_us < 66000) return;   /* 15fps，优先保住手势和 SPI 带宽 */
    s_last_bands_us = now;
    if (s_acc_count == 0) return;

    int packed = 0;
    const int scales[4] = { 2400, 1800, 1400, 1000 };
    for (int i = 0; i < 4; i++) {
        int v = level_from_acc(s_band_acc[i], s_acc_count, scales[i]);
        packed |= (v & 0xFF) << (i * 8);
    }
    int output = level_from_acc(s_out_acc, s_acc_count, 3000);
    ui_post_evt2(UI_EVT_MUSIC_PCM, packed, output, NULL);

    s_band_acc[0] = s_band_acc[1] = s_band_acc[2] = s_band_acc[3] = 0;
    s_out_acc = 0;
    s_acc_count = 0;
}

static void av_bands_task(void *arg)
{
    (void)arg;
    av_block_t block;
    for (;;) {
        if (xQueueReceive(s_q, &block, portMAX_DELAY) == pdTRUE) {
            av_process(block.mono, block.n);
        }
    }
}

/* 第一次喂数据时惰性建队列/任务；只在音频任务上下文调用一次。 */
static void av_ensure_task(void)
{
    if (s_task_init_done) return;
    s_task_init_done = true;

    s_q = xQueueCreate(AV_QUEUE_DEPTH, sizeof(av_block_t));
    if (s_q) {
        s_task_created = xTaskCreatePinnedToCore(av_bands_task, "av_bands", 3072,
                                                 NULL, AV_TASK_PRIO, NULL,
                                                 AV_TASK_CORE) == pdPASS;
    }
    if (!s_task_created && s_q) {
        vQueueDelete(s_q);
        s_q = NULL;
    }
}

void audio_visual_airplay_feed(const int16_t *pcm, size_t stereo_frames)
{
    if (pcm == NULL || stereo_frames == 0) return;

    av_ensure_task();

    /* 下混成单声道并抽取：音频任务只做加法 + 写队列，不做浮点运算。 */
    av_block_t block;
    block.n = 0;
    for (size_t i = 0; i < stereo_frames && block.n < AV_BLOCK_MAX;
         i += AV_DECIM) {
        block.mono[block.n++] =
            (int16_t)(((int32_t)pcm[2 * i] + (int32_t)pcm[2 * i + 1]) / 2);
    }
    if (block.n == 0) return;

    if (s_task_created) {
        /* 队列满说明分析任务落后：直接丢这一块，绝不阻塞音频任务。 */
        (void)xQueueSend(s_q, &block, 0);
    } else {
        /* 建任务失败时退回旧行为，功能不丢，只是仍在音频任务里算。 */
        av_process(block.mono, block.n);
    }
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
