#include "tone_gen.h"

#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp32_s3_szp.h"
#include "audio_out.h"
#include "audio_visual.h"
#include "psram_task.h"

/*
 * 合成约定：16000Hz / 16bit / 双声道（L=R 复制，I2S 恒定立体声槽位，免来回重配时钟）。
 * 每个音 = 若干 (频率, 时长) 段；段首尾 3ms 淡入淡出防爆音。
 */

#define TONE_RATE        16000
#define TONE_CHUNK       256     // 每次写 256 帧（立体声 256*4 字节）
#define TONE_FADE_SMP    48      // 3ms 淡入淡出
#define TONE_AMP         12000   // 峰值幅度（留余量防爆音）

typedef struct {
    int freq;      // Hz，0 = 静默
    int dur_ms;
} tone_seg_t;

static const tone_seg_t s_ding[]  = { {440, 70}, {880, 130} };
static const tone_seg_t s_dong[]  = { {880, 90}, {440, 160} };
static const tone_seg_t s_click[] = { {2000, 30} };
static const tone_seg_t s_siren[] = { {700, 280}, {950, 280} };
/* 假 TTS 旋律：模拟人声语调的随机感音串 */
static const tone_seg_t s_tts[]   = {
    {523, 120}, {659, 100}, {587, 140}, {0, 60},
    {523, 100}, {784, 130}, {659, 110}, {0, 60},
    {587, 120}, {523, 160}, {440, 220},
};

typedef struct {
    const tone_seg_t *segs;
    int seg_cnt;
    bool loop;
} tone_def_t;

static const tone_def_t s_tones[] = {
    [TONE_DING]  = { s_ding,  sizeof(s_ding)  / sizeof(tone_seg_t), false },
    [TONE_DONG]  = { s_dong,  sizeof(s_dong)  / sizeof(tone_seg_t), false },
    [TONE_CLICK] = { s_click, sizeof(s_click) / sizeof(tone_seg_t), false },
    [TONE_TTS]   = { s_tts,   sizeof(s_tts)   / sizeof(tone_seg_t), false },
    [TONE_SIREN] = { s_siren, sizeof(s_siren) / sizeof(tone_seg_t), true  },
};

static QueueHandle_t s_tone_q = NULL;   // 元素 = tone_id_t，-1 表示停止
static bool s_muted = false;

void tone_set_muted(bool muted)
{
    s_muted = muted;
}

/* 播放一个音；loop=true 时循环直到收到停止/新命令 */
static void tone_run(const tone_def_t *def)
{
    if (audio_out_airplay_active() || audio_out_voice_tts_active()) {
        return;   /* AirPlay/TTS 占用输出：提示音让路（不混音） */
    }

    int16_t *buf = heap_caps_malloc(TONE_CHUNK * 2 * sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc(TONE_CHUNK * 2 * sizeof(int16_t),
                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (buf == NULL) return;

    bool stop = false;
    while (!stop) {
        for (int s = 0; s < def->seg_cnt && !stop; s++) {
            int total = def->segs[s].dur_ms * TONE_RATE / 1000;
            double phase = 0.0;
            double phase_inc = 2.0 * M_PI * def->segs[s].freq / TONE_RATE;
            int done = 0;
            while (done < total) {
                int n = total - done;
                if (n > TONE_CHUNK) n = TONE_CHUNK;
                for (int i = 0; i < n; i++) {
                    int idx = done + i;
                    int32_t v = (int32_t)(sin(phase) * TONE_AMP);
                    phase += phase_inc;
                    /* 淡入淡出 */
                    if (idx < TONE_FADE_SMP) {
                        v = v * idx / TONE_FADE_SMP;
                    } else if (idx > total - TONE_FADE_SMP) {
                        v = v * (total - idx) / TONE_FADE_SMP;
                    }
                    buf[2 * i]     = (int16_t)v;   // L
                    buf[2 * i + 1] = (int16_t)v;   // R
                }
                audio_visual_tone_feed(buf, n);   /* 输出音量 → 嘴型/蓝色状态弧 */
                size_t written = 0;
                /* 经仲裁层写 I2S：AirPlay 会话期间返回错误 → 本次提示音直接放弃 */
                if (audio_out_write_tone(buf, n * 2 * sizeof(int16_t), &written,
                                         portMAX_DELAY) != ESP_OK) {
                    stop = true;
                    break;
                }
                done += n;

                /* 每块检查一次有没有新命令（停 siren / 打断） */
                int pending;
                if (xQueuePeek(s_tone_q, &pending, 0) == pdTRUE) {
                    stop = true;
                    break;
                }
            }
        }
        if (!def->loop) break;
    }

    heap_caps_free(buf);
}

static void tone_task(void *arg)
{
    int cmd;
    for (;;) {
        if (xQueueReceive(s_tone_q, &cmd, portMAX_DELAY) != pdTRUE) continue;
        if (cmd < 0) {   // 停止；AirPlay 活跃时绝不能误关它的 PA
            if (!audio_out_airplay_active() && !audio_out_voice_tts_active()) pa_en(0);
            continue;
        }
        if (s_muted) continue;            // 翻转静音中：不出声
        if (cmd >= (int)(sizeof(s_tones) / sizeof(s_tones[0]))) continue;
        if (audio_out_airplay_active() || audio_out_voice_tts_active()) continue;

        pa_en(1);                          // 开功放
        tone_run(&s_tones[cmd]);
        /* 队列里没有后续命令才关功放，避免连续提示音之间 PA 抖动。
         * 注意：AirPlay 会话期间提示音会立刻返回（闪避），此时绝不能把 PA 关掉，
         * 否则会把正在播放的 AirPlay 一起静音。 */
        if (!audio_out_airplay_active() && !audio_out_voice_tts_active() &&
            uxQueueMessagesWaiting(s_tone_q) == 0) {
            pa_en(0);
        }
    }
}

void tone_gen_init(void)
{
    s_tone_q = xQueueCreate(4, sizeof(int));
    /* 音频核：提示音写同一个 I2S TX，和 AirPlay 播放同核互斥更简单 */
#if CONFIG_FREERTOS_UNICORE
    const int core = 0;
    BaseType_t ok = hmi_task_create_psram(tone_task, "tone_task", 4096, NULL, 5, NULL, core);
#else
    const int core = 1;
    BaseType_t ok = hmi_task_create_psram(tone_task, "tone_task", 3072, NULL, 5, NULL, core);
#endif
    if (ok != pdPASS) {
        ESP_LOGW("tasks", "tone_task 创建失败（提示音降级，不重启）");
    } else {
        ESP_LOGI("tasks", "tone_task: core=%d prio=5 stack=psram", core);
    }
}

void tone_play(tone_id_t id)
{
    if (s_tone_q == NULL) return;
    int cmd = (int)id;
    xQueueSend(s_tone_q, &cmd, 0);
}

void tone_stop(void)
{
    if (s_tone_q == NULL) return;
    xQueueReset(s_tone_q);
    int cmd = -1;
    xQueueSend(s_tone_q, &cmd, 0);
}
