#pragma once

/* ui_theme —— 青花瓷自绘 UI 仍复用的少量 LVGL 颜色/字体/弹层主题与时钟状态。 */

#include "lvgl.h"
#include "ui_fonts.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 弹层与告警仍使用的中性色和语音状态色。 */
#define UI_COLOR_BG        lv_color_hex(0x141414)
#define UI_COLOR_CARD      lv_color_hex(0x303030)
#define UI_COLOR_ROW       lv_color_hex(0x262626)
#define UI_COLOR_TRACK     lv_color_hex(0x484848)
#define UI_COLOR_TEXT      lv_color_hex(0xFFFFFF)
#define UI_COLOR_LISTEN    lv_color_hex(0x5FD68A)
#define UI_COLOR_THINK     lv_color_hex(0xFFC857)
#define UI_COLOR_ALERT     lv_color_hex(0xFF6B6B)

/* 字体：中文 18 号 binfont（缺字回退 alipuhui20）。 */
#define UI_FONT_CN        (ui_font_cn())

#define UI_RADIUS_CARD    10
#define UI_RADIUS_BTN     12

/* 屏幕底色初始化（lv_scr_act 背景、无圆角无滚动） */
void ui_theme_init(void);

/* 标准容器：卡片 #303030，圆角 10、无边框无阴影（Toast 使用）。 */
void ui_theme_apply_card(lv_obj_t *obj);

/* 时钟：SNTP 对时成功后从假时钟切真实时间；新 UI 仅读取该状态。 */
void ui_theme_clock_set_real(bool real);
bool ui_theme_clock_is_real(void);

#ifdef __cplusplus
}
#endif
