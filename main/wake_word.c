#include "wake_word.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "airplay_esp32.h"
#include "audio_out.h"
#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "model_path.h"
#include "ui_intent.h"
#include "voice_ai.h"

static const char *TAG = "wake_word";

#ifndef WAKE_MODEL_NAME
#define WAKE_MODEL_NAME   "wn9_nihaoxiaoan_tts2"
#endif
#define WAKE_CORE         0
#define WAKE_PRIO         2
#define WAKE_STACK_BYTES  16384
#define WAKE_IDLE_DELAY_MS   50
#define WAKE_RESUME_DELAY_MS 1500

extern const uint8_t srmodels_bin_start[];

static int64_t now_ms(void)
{
    return (int64_t)(esp_timer_get_time() / 1000);
}

static bool wake_can_listen(void)
{
    /* 只看本地输出是否真正被 AirPlay 占用（44.1kHz 正在驱动喇叭），
     * 不要求 airplay_esp32_session_active()==false：暂停/空闲但会话未断时可正常监听。 */
    return voice_ai_is_idle() &&
           !audio_out_airplay_active() &&
           !audio_out_airplay_stop_pending();
}

static void wake_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "启动 WakeNet：model=%s core=%d prio=%d 初始内存 internal=%u B (largest=%u B) PSRAM=%u B",
             WAKE_MODEL_NAME, WAKE_CORE, WAKE_PRIO,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    srmodel_list_t *models = srmodel_load(srmodels_bin_start);
    const char *model_name = WAKE_MODEL_NAME;
    if (models != NULL && esp_srmodel_exists(models, WAKE_MODEL_NAME) < 0) {
        model_name = esp_srmodel_filter(models, ESP_WN_PREFIX, NULL);
    }
    if (model_name == NULL) {
        ESP_LOGE(TAG, "内嵌模型包中未找到 WakeNet 模型");
        vTaskDelete(NULL);
        return;
    }

    const esp_wn_iface_t *wn = esp_wn_handle_from_name(model_name);
    if (wn == NULL) {
        ESP_LOGE(TAG, "esp_wn_handle_from_name 失败：%s", model_name);
        vTaskDelete(NULL);
        return;
    }
    model_iface_data_t *wn_data = wn->create(model_name, DET_MODE_90);
    if (wn_data == NULL) {
        ESP_LOGE(TAG, "WakeNet create 失败（内存不足）：%s", model_name);
        vTaskDelete(NULL);
        return;
    }

    int chunk = wn->get_samp_chunksize(wn_data);
    int rate = wn->get_samp_rate(wn_data);
    int channels = wn->get_channel_num(wn_data);
    char *word_name = wn->get_word_name(wn_data, 1);
    ESP_LOGI(TAG, "WakeNet 就绪：model=%s 唤醒词=%s 词数=%d chunk=%d samples(%d ms) rate=%d ch=%d "
                  "threshold=%.3f 模型后内存 internal=%u B (largest=%u B) PSRAM=%u B",
             model_name, word_name ? word_name : "?", wn->get_word_num(wn_data),
             chunk, chunk * 1000 / (rate > 0 ? rate : 16000), rate, channels,
             wn->get_det_threshold ? wn->get_det_threshold(wn_data, 1) : 0.0f,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (rate != 16000 || channels != 1 || chunk <= 0) {
        ESP_LOGE(TAG, "模型参数不符合 16kHz 单声道直喂要求：rate=%d ch=%d chunk=%d",
                 rate, channels, chunk);
        vTaskDelete(NULL);
        return;
    }

    size_t raw_bytes = ((size_t)chunk * 4 * sizeof(int16_t) + 63u) & ~(size_t)63u;
    size_t mono_bytes = ((size_t)chunk * sizeof(int16_t) + 63u) & ~(size_t)63u;
    int16_t *raw = heap_caps_aligned_alloc(64, raw_bytes,
                                           MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    int16_t *mono = heap_caps_aligned_alloc(64, mono_bytes,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (raw == NULL || mono == NULL) {
        ESP_LOGE(TAG, "音频缓冲分配失败 raw=%p mono=%p", raw, mono);
        vTaskDelete(NULL);
        return;
    }

    const bool auto_slot = (CONFIG_HMI_VOICE_MIC_SLOT < 0);
    int slot = voice_ai_mic_slot_get();
    bool listening = false;
    bool was_paused_log = false;
    int read_errs = 0;
    int64_t resume_not_before = now_ms() + 500;
    int64_t last_stat_ms = now_ms();
    int64_t pause_since_ms = now_ms();
    int64_t next_pause_log_ms = pause_since_ms + 15000;
    int64_t voice_busy_since_ms = 0;
    int64_t auto_win_start_ms = now_ms();
    uint64_t auto_sq[4] = {0, 0, 0, 0};
    uint32_t auto_frames = 0;

    for (;;) {
        bool can_listen = wake_can_listen();
        if (!voice_ai_is_idle()) {
            if (voice_busy_since_ms == 0) voice_busy_since_ms = now_ms();
            /* 语音链路自身最长会话预算远低于 90s；超时未回 IDLE 触发兜底取消。 */
            if (now_ms() - voice_busy_since_ms >= 90000) {
                ESP_LOGW(TAG, "超时兜底恢复：voice 非 IDLE 已持续 %lld ms，强制请求回 IDLE 以恢复唤醒",
                         (long long)(now_ms() - voice_busy_since_ms));
                voice_ai_force_cancel_busy("wake_watchdog_90s");
                voice_busy_since_ms = now_ms();
            }
        } else {
            voice_busy_since_ms = 0;
        }

        if (!can_listen || now_ms() < resume_not_before) {
            if (listening) {
                listening = false;
                (void)audio_out_wake_mic_set_active(false);
                pause_since_ms = now_ms();
                next_pause_log_ms = pause_since_ms + 15000;
                ESP_LOGI(TAG, "暂停唤醒喂数（voice_idle=%d ap_out=%d ap_stop_pend=%d ap_sess=%d），PSRAM=%u B internal=%u B",
                         voice_ai_is_idle() ? 1 : 0, audio_out_airplay_active() ? 1 : 0,
                         audio_out_airplay_stop_pending() ? 1 : 0,
                         airplay_esp32_session_active() ? 1 : 0,
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
            } else if (!was_paused_log) {
                was_paused_log = true;
                pause_since_ms = now_ms();
                next_pause_log_ms = pause_since_ms + 15000;
                ESP_LOGI(TAG, "唤醒待机监听暂停中（voice_idle=%d ap_out=%d ap_stop_pend=%d ap_sess=%d）",
                         voice_ai_is_idle() ? 1 : 0, audio_out_airplay_active() ? 1 : 0,
                         audio_out_airplay_stop_pending() ? 1 : 0,
                         airplay_esp32_session_active() ? 1 : 0);
            }
            if (now_ms() >= next_pause_log_ms) {
                next_pause_log_ms = now_ms() + 15000;
                ESP_LOGW(TAG, "唤醒暂停兜底检查：已连续暂停 %lld ms 仍未恢复（voice_idle=%d ap_out=%d "
                              "ap_stop_pend=%d ap_sess=%d resume_in_ms=%lld）",
                         (long long)(now_ms() - pause_since_ms),
                         voice_ai_is_idle() ? 1 : 0, audio_out_airplay_active() ? 1 : 0,
                         audio_out_airplay_stop_pending() ? 1 : 0,
                         airplay_esp32_session_active() ? 1 : 0,
                         (long long)(resume_not_before - now_ms()));
            }
            vTaskDelay(pdMS_TO_TICKS(WAKE_IDLE_DELAY_MS));
            continue;
        }

        was_paused_log = false;
        if (!listening) {
            if (audio_out_wake_mic_set_active(true) != ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(WAKE_IDLE_DELAY_MS));
                continue;
            }
            /* 不调用 wn->clean：esp-sr 2.4.7 预编译 libwakenet.a 的 model_clean
             * 对 malloc(24) 的 6 元素队列数组越界遍历 9 项，clean 必现 LoadProhibited。 */
            listening = true;
            read_errs = 0;
            auto_win_start_ms = now_ms();
            memset(auto_sq, 0, sizeof(auto_sq));
            auto_frames = 0;
            ESP_LOGI(TAG, "恢复 16kHz 单声道喂数（mic_slot=%d，此前暂停 %lld ms）",
                     slot, (long long)(now_ms() - pause_since_ms));
        }

        if (!wake_can_listen()) {
            continue;
        }
        esp_err_t err = audio_out_wake_mic_read(raw, chunk * 4 * (int)sizeof(int16_t));
        if (err != ESP_OK) {
            listening = false;
            (void)audio_out_wake_mic_set_active(false);
            if (++read_errs >= 5) {
                ESP_LOGW(TAG, "唤醒读麦连续失败（%s），1s 后重试", esp_err_to_name(err));
                read_errs = 0;
                resume_not_before = now_ms() + 1000;
            } else {
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            continue;
        }
        read_errs = 0;
        if (!wake_can_listen()) {
            continue;
        }

        if (auto_slot) {
            for (int ch = 0; ch < 4; ch++) {
                uint64_t sq = 0;
                for (int i = 0; i < chunk; i++) {
                    int32_t v = raw[i * 4 + ch];
                    sq += (uint64_t)((int64_t)v * (int64_t)v);
                }
                auto_sq[ch] += sq;
            }
            auto_frames += (uint32_t)chunk;
            if (now_ms() - auto_win_start_ms >= 1000) {
                double rms[4];
                int best = 0;
                for (int ch = 0; ch < 4; ch++) {
                    rms[ch] = sqrt((double)auto_sq[ch] / (double)(auto_frames > 0 ? auto_frames : 1));
                    if (rms[ch] > rms[best]) best = ch;
                }
                if (best != slot && rms[best] > rms[slot] * 1.2) {
                    slot = best;
                    voice_ai_set_auto_mic_slot(slot);
                    ESP_LOGI(TAG, "自动选麦切换 mic_slot=%d 四路RMS=[%.0f,%.0f,%.0f,%.0f]",
                             slot, rms[0], rms[1], rms[2], rms[3]);
                }
                auto_win_start_ms = now_ms();
                memset(auto_sq, 0, sizeof(auto_sq));
                auto_frames = 0;
            }
        }

        for (int i = 0; i < chunk; i++) {
            mono[i] = raw[i * 4 + slot];
        }
        int r = (int)wn->detect(wn_data, mono);
        if (r > 0) {
            ESP_LOGI(TAG, "检测到唤醒词！index=%d word=%s -> 投递 INTENT_PTT（与 BOOT 短按一致）",
                     r, wn->get_word_name(wn_data, r) ? wn->get_word_name(wn_data, r) : "?");
            listening = false;
            (void)audio_out_wake_mic_set_active(false);
            voice_ai_set_auto_mic_slot(slot);
            (void)intent_post(INTENT_PTT, 0);
            resume_not_before = now_ms() + WAKE_RESUME_DELAY_MS;
        }

        if (now_ms() - last_stat_ms >= 60000) {
            last_stat_ms = now_ms();
            ESP_LOGI(TAG, "运行统计：栈 HWM=%u B internal=%u B (largest=%u B) PSRAM=%u B",
                     (unsigned)uxTaskGetStackHighWaterMark(NULL),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        }
    }
}

bool wake_word_start(void)
{
    TaskHandle_t handle = NULL;
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        wake_task, "wake_word", WAKE_STACK_BYTES, NULL, WAKE_PRIO,
        &handle, WAKE_CORE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "创建 wake_word 任务失败");
        return false;
    }
    return true;
}
