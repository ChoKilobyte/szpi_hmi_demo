/*
 * buttons.c —— 硬件按键垫片
 *
 * 上游支持播放/暂停、音量、上一首/下一首等外接按键（board_common.h 的
 * BTN_*_GPIO）。本板这几个 GPIO 全部未接（Kconfig 里一律 -1），而本工程的人机
 * 交互走 LVGL 触摸 + BOOT 键 + 手势，因此这里只提供空实现，省掉 boards 组件依赖。
 */

#include "buttons.h"

esp_err_t buttons_init(void)
{
    return ESP_OK;
}
