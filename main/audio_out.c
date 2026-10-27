#include "audio_out.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp32_s3_szp.h"

static const char *TAG = "audio_out";

#define LOCAL_RATE_HZ   CODEC_DEFAULT_SAMPLE_RATE   /* 16kHz：本机提示音 */
#define AIRPLAY_RATE_HZ 44100                       /* AirPlay 原生采样率 */

static SemaphoreHandle_t s_lock = NULL;
static bool s_airplay_active = false;
static bool s_alert_override = false;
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

void audio_out_set_hw_volume(int vol)
{
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    s_hw_volume = vol;
    if (!s_airplay_active && !s_alert_override) {
        bsp_codec_volume_set(s_hw_volume, NULL);   /* 会话中由 AirPlay 软件增益负责，不重复衰减 */
    }
}

void audio_out_set_alert_override(bool enabled)
{
    if (s_alert_override == enabled) return;
    s_alert_override = enabled;
    /* s_hw_volume 始终保存告警前的本机音量；期间到来的音量变更只延迟硬件写入。 */
    bsp_codec_volume_set(enabled ? 100 : s_hw_volume, NULL);
}

esp_err_t audio_out_airplay_begin(void)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* 先立旗：提示音立刻让路（正在写的那一块写完就停） */
    s_airplay_active = true;

    esp_err_t ret = ESP_OK;

    /* 全双工对共享 BCK/WS：切 TX 时钟前必须先关录音口，否则 ESP7210 会被带跑，
     * 且 esp_codec_dev 会以「两侧采样率冲突」拒绝切换。 */
    esp_err_t err = bsp_codec_mic_enable(false, LOCAL_RATE_HZ);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "关闭录音口失败：%s", esp_err_to_name(err));
    }

    ret = bsp_codec_set_out_fs(AIRPLAY_RATE_HZ, CODEC_DEFAULT_BIT_WIDTH, I2S_SLOT_MODE_STEREO);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "切换到 44.1kHz 失败：%s", esp_err_to_name(ret));
    }
    bsp_codec_volume_set(s_alert_override ? 100 : s_hw_volume, NULL);
    pa_en(1);

    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "输出交给 AirPlay：%d Hz / 16bit / 立体声，麦克风已关闭", AIRPLAY_RATE_HZ);
    return ret;
}

esp_err_t audio_out_airplay_end(void)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);

    esp_err_t ret = bsp_codec_set_out_fs(LOCAL_RATE_HZ, CODEC_DEFAULT_BIT_WIDTH, I2S_SLOT_MODE_STEREO);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "切回 16kHz 失败：%s", esp_err_to_name(ret));
    }

    esp_err_t err = bsp_codec_mic_enable(true, LOCAL_RATE_HZ);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "重开录音口失败：%s", esp_err_to_name(err));
    }

    bsp_codec_volume_set(s_alert_override ? 100 : s_hw_volume, NULL);
    pa_en(0);
    s_airplay_active = false;

    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "输出收回本机：%d Hz，麦克风已恢复", LOCAL_RATE_HZ);
    return ret;
}

esp_err_t audio_out_write_tone(const void *buf, size_t len, size_t *written, uint32_t timeout_ms)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_airplay_active) {
        return ESP_ERR_INVALID_STATE;   /* AirPlay 占着输出：提示音闪避 */
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* 拿到锁后再判一次：可能刚好被 AirPlay 会话抢在前面。
     * 用裸 I2S 写 + 有限超时：即使 DMA 满也只等 ~200ms，不会把互斥锁
     * 无限期占住（否则路由任务的音量设置会被拖住）。 */
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (!s_airplay_active) {
        uint32_t wait_ms = (timeout_ms == portMAX_DELAY) ? 200 : timeout_ms;
        ret = bsp_i2s_write_raw(buf, len, written, wait_ms);
    }
    xSemaphoreGive(s_lock);
    return ret;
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
