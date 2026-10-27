/*
 * led.c —— LED 垫片
 *
 * 上游用 WS2812 (led_strip) 做状态灯；本板没有该灯带（PCA9557/无 RGB 灯珠），
 * 因此把 led.h 的接口实现成空操作，省掉 led_strip 依赖。
 */

#include "led.h"

#include <stddef.h>

void led_init(void) {}

void led_audio_feed(const int16_t *pcm, size_t stereo_samples)
{
    (void)pcm;
    (void)stereo_samples;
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
