#pragma once

/* ui_theme —— 视觉设计系统的代码化身（《人机交互界面设计》§3.2/§3.3）
 *
 * 色板与层级参考 HEI_MAO_POD2（深色、白强调、金色点缀、扁平无阴影）：
 * 页面 #141414 / 卡片 #303030 / 列表行 #262626 / 滑条槽 #484848；
 * 文字白 → #CCC → #AAA → #888 四级；圆角 10–12，间距 8–12。
 * 小屏保留功能状态色（聆听绿/思考琥珀/告警红/音乐紫），但收敛饱和度。
 */

#include "lvgl.h"
#include "ui_fonts.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 配色 */
#define UI_COLOR_BG        lv_color_hex(0x141414)  // 页面背景
#define UI_COLOR_BG_DARK   lv_color_hex(0x101010)  // 更深一层（锁屏/弹层）
#define UI_COLOR_CARD      lv_color_hex(0x303030)  // 卡片/控件
#define UI_COLOR_ROW       lv_color_hex(0x262626)  // 列表行/气泡
#define UI_COLOR_TRACK     lv_color_hex(0x484848)  // 滑条/进度槽
#define UI_COLOR_TEXT      lv_color_hex(0xFFFFFF)  // 主文字/主强调
#define UI_COLOR_TEXT2     lv_color_hex(0xCCCCCC)  // 次文字
#define UI_COLOR_CAPTION   lv_color_hex(0xAAAAAA)  // 说明/单位
#define UI_COLOR_TEXT_MUTED lv_color_hex(0x888888) // 弱化文字
#define UI_COLOR_ACCENT    lv_color_hex(0xFFFFFF)  // 主强调（白）
#define UI_COLOR_ON_ACCENT lv_color_hex(0x000000)  // 白底上的文字
#define UI_COLOR_GOLD      lv_color_hex(0xFFD700)  // 唯一高饱和点缀（充电/AirPlay）
#define UI_COLOR_LISTEN    lv_color_hex(0x5FD68A)  // 聆听绿
#define UI_COLOR_THINK     lv_color_hex(0xFFC857)  // 思考琥珀
#define UI_COLOR_SPEAK     lv_color_hex(0xFFFFFF)  // 说话白
#define UI_COLOR_MUSIC     lv_color_hex(0xB9A7FF)  // 音乐紫
#define UI_COLOR_ALERT     lv_color_hex(0xFF6B6B)  // 告警红
#define UI_COLOR_OFFLINE   lv_color_hex(0x6E6E6E)  // 离线灰

/* 字体：中文 18 号 binfont（缺字回退 alipuhui20），数字/英文 Montserrat */
#define UI_FONT_CN        (ui_font_cn())
#define UI_FONT_NUM_XS    (&lv_font_montserrat_14)
#define UI_FONT_NUM_S     (&lv_font_montserrat_20)
#define UI_FONT_NUM_M     (&lv_font_montserrat_24)
#define UI_FONT_NUM_L     (&lv_font_montserrat_32)
#define UI_FONT_NUM_XL    (&lv_font_montserrat_48)

/* 布局网格（§3.1）—— 状态栏/页点高度不变，保证内容区仍为 192px */
#define UI_STATUS_BAR_H   24
#define UI_PAGE_DOTS_H    24
#define UI_CONTENT_H      (240 - UI_STATUS_BAR_H - UI_PAGE_DOTS_H)  // 192
#define UI_CONTENT_Y      UI_STATUS_BAR_H
#define UI_MARGIN_X       12

/* 圆角 / 间距 / 动画（参考项目 350ms；小屏取更短，避免拖影） */
#define UI_RADIUS_CARD    10
#define UI_RADIUS_BTN     12
#define UI_RADIUS_PILL    999
#define UI_SPACE_XS       4
#define UI_SPACE_S        8
#define UI_SPACE_M        12
#define UI_ANIM_MS        220
#define UI_ANIM_FAST_MS   150

/* 屏幕底色初始化（lv_scr_act 背景、无圆角无滚动） */
void ui_theme_init(void);

/* 标准容器：卡片 #303030 / 列表行 #262626，圆角 10、无边框无阴影 */
void ui_theme_apply_card(lv_obj_t *obj);
void ui_theme_apply_row(lv_obj_t *obj);
void ui_theme_apply_page(lv_obj_t *obj);

/* 控件：白强调滑条（槽 #484848）、白选中开关、主/次按钮 */
void ui_theme_apply_slider(lv_obj_t *slider);
void ui_theme_apply_switch(lv_obj_t *sw);
void ui_theme_apply_btn(lv_obj_t *btn, bool primary);
void ui_theme_apply_pill(lv_obj_t *btn, bool selected);

/* 按压 0.94 缩放回弹（小面积，只作用于按钮自身） */
void ui_theme_add_press_bounce(lv_obj_t *btn);

/* 时钟：未对时前是上电自增的假时钟，SNTP 同步成功后无缝切真实时间（localtime） */
void ui_theme_clock_tick(void);                    // 每秒调用一次（真实时钟下为空操作）
void ui_theme_clock_str(char *buf, int buf_len);   // "HH:MM"
void ui_theme_clock_date_str(char *buf, int buf_len);  // "周四 10月16日"
void ui_theme_clock_set_real(bool real);           // SNTP 同步成功后置 true
bool ui_theme_clock_is_real(void);

#ifdef __cplusplus
}
#endif
