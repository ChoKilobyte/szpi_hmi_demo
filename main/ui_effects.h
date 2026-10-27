#pragma once

/* ui_effects —— 动效（§3.4）：唤醒绿色波纹等 LVGL 属性动画 */

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 唤醒瞬间：绿色圆环自底部扩散（300ms，缩放+透明度） */
void ui_effects_wake_ripple(void);

#ifdef __cplusplus
}
#endif
