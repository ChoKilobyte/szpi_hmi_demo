/*
 * led.c —— LED 垫片
 *
 * 上游用 WS2812 (led_strip) 做状态灯；本板没有该灯带（PCA9557/无 RGB 灯珠），
 * 因此把 led.h 的接口实现成空操作，省掉 led_strip 依赖。
 */

#include "led.h"

#include <stddef.h>

static led_audio_analytics_cb_t s_analytics_cb;

void led_init(void) {}

void led_audio_set_analytics_cb(led_audio_analytics_cb_t cb)
{
    s_analytics_cb = cb;
}

void led_audio_feed(const int16_t *pcm, size_t stereo_samples)
{
    if (s_analytics_cb && pcm) {
        s_analytics_cb(pcm, stereo_samples);
    }
}

void led_set_error(bool error)
{
    (void)error;
}

esp_err_t led_set_brightness(uint8_t brightness)
{
    (void)brightness;
    return ESP_OK;
}

uint8_t led_get_brightness(void)
{
    return 0;
}
