#include "audio_out.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp32_s3_szp.h"
#include "airplay_esp32.h"

static const char *TAG = "audio_out";

#define LOCAL_RATE_HZ   CODEC_DEFAULT_SAMPLE_RATE   /* 16kHz：本机提示音 */
#define AIRPLAY_RATE_HZ 44100                       /* AirPlay 原生采样率 */

static SemaphoreHandle_t s_lock = NULL;
static bool s_airplay_active = false;
static bool s_airplay_stop_pending = false;
static bool s_alert_override = false;
static bool s_voice_active = false;
static bool s_voice_tts = false;
static int s_hw_volume = VOLUME_DEFAULT;

esp_err_t audio_out_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }
    return s_lock ? ESP_OK : ESP_ERR_NO_MEM;
}

bool audio_out_airplay_active(void)
{
    return s_airplay_active;
}

bool audio_out_airplay_stop_pending(void)
{
    if (s_lock == NULL) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool pending = s_airplay_stop_pending;
    xSemaphoreGive(s_lock);
    return pending;
}

bool audio_out_voice_active(void)
{
    return s_voice_active;
}

bool audio_out_voice_tts_active(void)
{
    return s_voice_tts;
}

void audio_out_set_hw_volume(int vol)
{
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_hw_volume = vol;
    if (!s_airplay_active && !s_alert_override && !s_airplay_stop_pending) {
        bsp_codec_volume_set(s_hw_volume, NULL);   /* 会话中由 AirPlay 软件增益负责，不重复衰减 */
    }
    xSemaphoreGive(s_lock);
}

void audio_out_set_alert_override(bool enabled)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_alert_override != enabled) {
        s_alert_override = enabled;
        /* 告警抢占语音：VOICE 立即失效，后续播放任务写入口会返回失败。 */
        if (enabled) {
            s_voice_active = false;
            s_voice_tts = false;
        }
        /* s_hw_volume 始终保存告警前的本机音量；期间到来的音量变更只延迟硬件写入。 */
        if (s_airplay_stop_pending) {
            ESP_LOGW(TAG, "AirPlay 停写未确认，延迟告警音量切换");
        } else {
            bsp_codec_volume_set(enabled ? 100 : s_hw_volume, NULL);
        }
    }
    xSemaphoreGive(s_lock);
}

/* 在 audio_out 锁内恢复本机输出参数。调用前必须已确认 AirPlay 停写。 */
static esp_err_t audio_out_restore_local_locked(void)
{
    esp_err_t err = bsp_codec_set_out_fs(LOCAL_RATE_HZ, CODEC_DEFAULT_BIT_WIDTH,
                                         I2S_SLOT_MODE_STEREO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "切回 16kHz 失败：%s", esp_err_to_name(err));
        return err;   /* 输出时钟未确认，不在错误采样率下重开录音口 */
    }
    err = bsp_codec_mic_enable(true, LOCAL_RATE_HZ);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "重开录音口失败：%s", esp_err_to_name(err));
    }
    bsp_codec_volume_set(s_alert_override ? 100 : s_hw_volume, NULL);
    return ESP_OK;
}

esp_err_t audio_out_airplay_begin(void)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);

    /* 语音会话持有输出期间，AirPlay 只保留网络会话，不切 44.1k、不抢 PA。 */
    if (s_voice_active) {
        ESP_LOGI(TAG, "VOICE 占用输出：AirPlay 仅保留会话，暂不激活 44.1kHz");
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    /* 幂等：已经激活时不再重复 begin（避免重复切频/双写 DMA）。 */
    if (s_airplay_active) {
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    /* 上一轮停写尚未确认时禁止重新激活 44.1kHz，等内部清场重试完成。 */
    if (s_airplay_stop_pending) {
        ESP_LOGW(TAG, "AirPlay 停写未确认，拒绝重复 begin 激活 44.1kHz");
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }

    /* 告警始终拥有本机输出。新会话只记录网络生命周期，不得在告警期间激活 44.1k 播放。 */
    if (s_alert_override) {
        esp_err_t ret = airplay_esp32_set_session_output_active(false);
        s_airplay_stop_pending = ret != ESP_OK;
        s_airplay_active = false;
        if (ret == ESP_OK) ret = audio_out_restore_local_locked();
        pa_en(1);
        xSemaphoreGive(s_lock);
        return ret;
    }

    /* 全双工共享 BCK/WS：先关录音口，再切 TX 时钟。任一步失败都保持静默。 */
    esp_err_t ret = bsp_codec_mic_enable(false, LOCAL_RATE_HZ);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "关闭录音口失败，取消 AirPlay 激活：%s", esp_err_to_name(ret));
        pa_en(0);
        xSemaphoreGive(s_lock);
        return ret;
    }

    ret = bsp_codec_set_out_fs(AIRPLAY_RATE_HZ, CODEC_DEFAULT_BIT_WIDTH, I2S_SLOT_MODE_STEREO);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "切换到 44.1kHz 失败，取消 AirPlay 激活：%s", esp_err_to_name(ret));
        s_airplay_active = false;
        pa_en(0);
        audio_out_restore_local_locked();
        xSemaphoreGive(s_lock);
        return ret;
    }

    /* codec 正确后才占有输出；playback 状态迁移与采样率切换在同一把仲裁锁内完成。 */
    s_airplay_active = true;
    /* AirPlay 的总增益 = 远端 Q15 × 本机 Q15；codec 保持满幅，避免本机音量衰减两次。 */
    bsp_codec_volume_set(100, NULL);
    airplay_esp32_set_local_volume(s_hw_volume);
    ret = airplay_esp32_set_session_output_active(true);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "AirPlay 播放激活失败：%s", esp_err_to_name(ret));
        s_airplay_active = false;
        pa_en(0);
        audio_out_restore_local_locked();
        xSemaphoreGive(s_lock);
        return ret;
    }
    s_airplay_stop_pending = false;
    pa_en(1);

    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "输出交给 AirPlay：%d Hz / 16bit / 立体声，麦克风已关闭", AIRPLAY_RATE_HZ);
    return ESP_OK;
}

static esp_err_t audio_out_airplay_stop(bool full_flush)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);

    /* 语音期间 AirPlay 会话结束/暂停：只停组件输出，绝不重配 codec/PA/麦克风。 */
    if (s_voice_active) {
        esp_err_t ret = full_flush ? airplay_esp32_set_session_output_active(false)
                                   : airplay_esp32_set_output_active(false);
        s_airplay_stop_pending = ret != ESP_OK;
        s_airplay_active = false;
        xSemaphoreGive(s_lock);
        return ret;
    }

    /* 锁顺序固定为 audio_out -> playback；告警暂停/恢复也走同一仲裁入口。 */
    bool was_airplay_active = s_airplay_active;
    esp_err_t ret = full_flush ? airplay_esp32_set_session_output_active(false)
                               : airplay_esp32_set_output_active(false);
    s_airplay_stop_pending = ret != ESP_OK;
    /* 即使停写暂未确认，也先释放本机仲裁状态；session 任务会重试完整清场。 */
    s_airplay_active = false;
    if (ret == ESP_OK) {
        ret = audio_out_restore_local_locked();
    } else {
        ESP_LOGE(TAG, "停写未确认，暂保持 codec 并等待重试：%s", esp_err_to_name(ret));
    }
    if (!s_airplay_stop_pending) {
        /* 停写失败时保持原音量；100ms 重试成功后再应用告警/本机音量。 */
        bsp_codec_volume_set(s_alert_override ? 100 : s_hw_volume, NULL);
    }
    if (s_alert_override) {
        pa_en(1);                          /* 红屏告警绝不能被会话结束静音 */
    } else if (was_airplay_active) {
        pa_en(0);                          /* 仅首次收回时关 PA，重试不得切断本机提示音 */
    }

    xSemaphoreGive(s_lock);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "输出收回本机：%d Hz，麦克风已恢复", LOCAL_RATE_HZ);
    }
    return ret;
}

esp_err_t audio_out_airplay_end(void)
{
    return audio_out_airplay_stop(true);    /* 会话结束：清接收缓冲和时序锚点 */
}

esp_err_t audio_out_airplay_pause(void)
{
    return audio_out_airplay_stop(false);   /* 告警暂停：保留锚点，恢复后 late-drop 追实时 */
}

esp_err_t audio_out_write_tone(const void *buf, size_t len, size_t *written, uint32_t timeout_ms)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_airplay_active || (s_voice_active && s_voice_tts)) {
        return ESP_ERR_INVALID_STATE;   /* AirPlay 占着输出：提示音闪避 */
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* 拿到锁后再判一次：可能刚好被 AirPlay 会话抢在前面。
     * 用裸 I2S 写 + 有限超时：即使 DMA 满也只等 ~200ms，不会把互斥锁
     * 无限期占住（否则路由任务的音量设置会被拖住）。 */
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (!s_airplay_active && !(s_voice_active && s_voice_tts)) {
        uint32_t wait_ms = (timeout_ms == portMAX_DELAY) ? 200 : timeout_ms;
        ret = bsp_i2s_write_raw(buf, len, written, wait_ms);
    }
    xSemaphoreGive(s_lock);
    return ret;
}

esp_err_t audio_out_voice_acquire(void)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_alert_override || s_airplay_active || s_airplay_stop_pending) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_voice_active) {
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    /* 全双工共享时钟：先关录音口，未确认关闭前绝不切换输出采样率。 */
    esp_err_t ret = bsp_codec_mic_enable(false, LOCAL_RATE_HZ);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "VOICE 取得输出前关麦失败，取消切频：%s", esp_err_to_name(ret));
        pa_en(0);
        xSemaphoreGive(s_lock);
        return ret;
    }
    ret = bsp_codec_set_out_fs(LOCAL_RATE_HZ, CODEC_DEFAULT_BIT_WIDTH,
                               I2S_SLOT_MODE_STEREO);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "VOICE 切 16kHz 失败：%s", esp_err_to_name(ret));
        pa_en(0);
        xSemaphoreGive(s_lock);
        return ret;
    }
    s_voice_active = true;
    s_voice_tts = false;
    pa_en(0);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t audio_out_voice_mic_enable(bool enable)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_voice_active) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = bsp_codec_mic_enable(enable, LOCAL_RATE_HZ);
    if (ret == ESP_OK && enable) {
        pa_en(0);
    }
    xSemaphoreGive(s_lock);
    return ret;
}

esp_err_t audio_out_wake_mic_set_active(bool active)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = s_airplay_active || s_airplay_stop_pending || s_voice_active || s_alert_override;
    esp_err_t ret = ESP_OK;
    if (active) {
        if (busy) {
            ret = ESP_ERR_INVALID_STATE;
        } else {
            ret = bsp_codec_mic_enable(true, LOCAL_RATE_HZ);
        }
    } else if (!s_airplay_active && !s_voice_active && !s_alert_override) {
        ret = bsp_codec_mic_enable(false, LOCAL_RATE_HZ);
    }
    xSemaphoreGive(s_lock);
    return ret;
}

esp_err_t audio_out_wake_mic_read(int16_t *raw4ch, int len_bytes)
{
    if (s_lock == NULL || raw4ch == NULL || len_bytes <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_airplay_active || s_airplay_stop_pending || s_voice_active || s_alert_override) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = bsp_get_feed_data(true, raw4ch, len_bytes);
    xSemaphoreGive(s_lock);
    return ret;
}

esp_err_t audio_out_voice_prepare_play(uint32_t sample_rate, uint32_t bits,
                                       uint8_t channels)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (bits != 16 || (channels != 1 && channels != 2) ||
        sample_rate < 8000 || sample_rate > 96000) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_voice_active || s_alert_override || s_airplay_active ||
        s_airplay_stop_pending) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = bsp_codec_mic_enable(false, LOCAL_RATE_HZ);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "VOICE TTS 前关麦失败，拒绝切换 %uHz：%s",
                 (unsigned)sample_rate, esp_err_to_name(ret));
        s_voice_tts = false;
        pa_en(0);
        xSemaphoreGive(s_lock);
        return ret;
    }
    ret = bsp_codec_set_out_fs(sample_rate, bits, I2S_SLOT_MODE_STEREO);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "VOICE TTS 切 %uHz 失败：%s", (unsigned)sample_rate,
                 esp_err_to_name(ret));
        pa_en(0);
        xSemaphoreGive(s_lock);
        return ret;
    }
    s_voice_tts = true;
    bsp_codec_volume_set(s_alert_override ? 100 : s_hw_volume, NULL);
    pa_en(1);
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "VOICE TTS 输出：%u Hz / 16bit / 原 %u ch → 立体声槽位",
             (unsigned)sample_rate, (unsigned)channels);
    return ESP_OK;
}

esp_err_t audio_out_voice_write(const void *buf, size_t len, size_t *written,
                                uint32_t timeout_ms)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_airplay_active || s_alert_override || !s_voice_active || !s_voice_tts) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (!s_airplay_active && !s_alert_override && s_voice_active && s_voice_tts) {
        uint32_t wait_ms = (timeout_ms == portMAX_DELAY) ? 200 : timeout_ms;
        if (wait_ms > 200) wait_ms = 200;
        ret = bsp_i2s_write_raw(buf, len, written, wait_ms);
    }
    xSemaphoreGive(s_lock);
    return ret;
}

void audio_out_voice_release(void)
{
    if (s_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_voice_active && !s_voice_tts) {
        xSemaphoreGive(s_lock);
        return;
    }
    s_voice_active = false;
    s_voice_tts = false;
    if (s_alert_override) {
        /* 告警保留 PA 与 codec 控制权，只释放语音所有权。 */
        xSemaphoreGive(s_lock);
        return;
    }
    pa_en(0);
    esp_err_t mic_err = bsp_codec_mic_enable(false, LOCAL_RATE_HZ);
    if (mic_err != ESP_OK) {
        ESP_LOGE(TAG, "VOICE 释放前关麦失败，保持当前输出时钟不切回本地：%s",
                 esp_err_to_name(mic_err));
        xSemaphoreGive(s_lock);
        return;
    }
    (void)audio_out_restore_local_locked();
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "VOICE 释放输出：恢复本机 %d Hz", LOCAL_RATE_HZ);
}

void audio_out_voice_abort(void)
{
    if (s_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_voice_active) {
        (void)bsp_codec_mic_enable(false, LOCAL_RATE_HZ);
    }
    s_voice_active = false;
    s_voice_tts = false;
    if (!s_airplay_active && !s_alert_override) {
        pa_en(0);
    }
    xSemaphoreGive(s_lock);
}

esp_err_t audio_out_selftest(void)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);

    ESP_LOGI(TAG, "自检开始：模拟 AirPlay 会话的采样率切换顺序");
    esp_err_t e_mic_off = bsp_codec_mic_enable(false, LOCAL_RATE_HZ);
    ESP_LOGI(TAG, "自检[1/4] 关录音口 (ES7210): %s", esp_err_to_name(e_mic_off));

    esp_err_t e_441 = bsp_codec_set_out_fs(AIRPLAY_RATE_HZ, CODEC_DEFAULT_BIT_WIDTH,
                                           I2S_SLOT_MODE_STEREO);
    ESP_LOGI(TAG, "自检[2/4] 播放口切 44.1k (ES8311): %s", esp_err_to_name(e_441));

    esp_err_t e_16 = bsp_codec_set_out_fs(LOCAL_RATE_HZ, CODEC_DEFAULT_BIT_WIDTH,
                                          I2S_SLOT_MODE_STEREO);
    ESP_LOGI(TAG, "自检[3/4] 播放口切回 16k: %s", esp_err_to_name(e_16));

    esp_err_t e_mic_on = bsp_codec_mic_enable(true, LOCAL_RATE_HZ);
    ESP_LOGI(TAG, "自检[4/4] 重开录音口: %s", esp_err_to_name(e_mic_on));

    bsp_codec_volume_set(s_hw_volume, NULL);
    xSemaphoreGive(s_lock);

    if (e_441 != ESP_OK) {
        ESP_LOGE(TAG, "自检结论：44.1kHz 切换失败 —— AirPlay 将无声，需查 ES8311 配置");
    } else {
        ESP_LOGI(TAG, "自检结论：44.1kHz 切换正常（codec/I2S 路径可用）");
    }
    return e_441;
}
