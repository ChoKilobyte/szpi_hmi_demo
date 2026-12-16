#pragma once

/*
 * ui_qh_draw —— 青花瓷视觉体系的公共绘制原语（P0 自绘内核）
 *
 * 只依赖 s3_hd_render + ui_bitmap_font，不依赖 LVGL/ESP-IDF，便于在主机
 * 侧用 tools/preview_qh_pages.c 复现三张功能页。纹样全部由代码画线/圆弧
 * 组成，不引入任何图片素材（Flash 余量只留给字库与业务）。
 */

#include <stdbool.h>
#include <stdint.h>

#include "s3_hd_render.h"
#include "ui_bitmap_font.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 青花瓷 token（RGB565，按 ui_qinghua_mockup.html 的 :root 换算）。 */
#define QH_BG          0xF7BE /* #F7F5F0 白瓷底 */
#define QH_PAPER_DEEP  0xEF5C /* #EFEAE0 */
#define QH_WHITE       0xFFFF
#define QH_WARM_WHITE  0xFFFE /* #FEFDFA，釉面暖白 */

#define QH_BLUE        0x22B4 /* #2255A4 主钴蓝 */
#define QH_BLUE_DEEP   0x11CD /* #16386E */
#define QH_BLUE_MID    0x3B76 /* #3F6FB0 */
#define QH_BLUE_SOFT   0x7CF9 /* #7E9FCB */
#define QH_BLUE_LIGHT  0xAE1B /* #A9C1DF */
#define QH_BLUE_WASH   0xEF7F /* #E9EFF8 */
#define QH_BLUE_MIST   0xF7BF /* #F2F6FB */
#define QH_CTA_BG      0xEF9F /* #EEF4FC */

#define QH_INK         0x1926 /* #1D2733 */
#define QH_INK2        0x530E /* #556274 */
#define QH_INK3        0x8494 /* #8792A3 */
#define QH_INK4        0xAD98 /* #A8B2C0 */

#define QH_GREEN       0x2C67 /* #2D8C3C */
#define QH_AMBER       0xDBA0 /* #D97706 */
#define QH_RED         0xB1C5 /* #B23A2F */

#define QH_TRACK       0xE75E /* #E4E9F1 */
#define QH_SWITCH_OFF  0xE75E
#define QH_ICON_BG     0xF7BF /* #F2F6FC */
#define QH_ICON_BG2    0xEF7F /* #E8EFF9 */
#define QH_OFFLINE_BG  0xF79E /* #F1F2F4 */

/* RGB888 通道，供半透明混合使用。 */
#define QH_BLUE_R     34
#define QH_BLUE_G     85
#define QH_BLUE_B     164
#define QH_INK_R      29
#define QH_INK_G      39
#define QH_INK_B      51

/* 基础：背景、线、圆弧、圆角描边、点。坐标均为屏幕/画布坐标。 */
void qh_fill_bg(s3_hd_canvas_t *c);
void qh_line(s3_hd_canvas_t *c, int x0, int y0, int x1, int y1,
             uint16_t color, uint8_t alpha);
void qh_arc(s3_hd_canvas_t *c, int cx, int cy, int r, int start_deg, int end_deg,
            uint16_t color, uint8_t alpha);
void qh_circle_outline(s3_hd_canvas_t *c, int cx, int cy, int r,
                       uint16_t color, uint8_t alpha);
void qh_stroke_round(s3_hd_canvas_t *c, int x, int y, int w, int h, int r,
                     uint16_t color, uint8_t alpha);
void qh_dot(s3_hd_canvas_t *c, int cx, int cy, int d, uint16_t color, uint8_t alpha);

/* 瓷卡：白釉底 + 外钴蓝线 + 3px 内描边 + 淡投影 + 可选四角莲纹。 */
void qh_card(s3_hd_canvas_t *c, int x, int y, int w, int h, int r,
             bool corners, bool inner_line);
void qh_corner(s3_hd_canvas_t *c, int x, int y, int size, int which, uint8_t alpha);

/* 云纹分隔：两侧渐隐细线 + 中央如意云头；回纹头带：12px 循环。 */
void qh_cloud_divider(s3_hd_canvas_t *c, int x, int y, int w, uint8_t alpha);
void qh_meander_band(s3_hd_canvas_t *c, int x, int y, int w, int h, uint8_t alpha);

/* 文本（UTF-8）：y 为行顶；ellipsis 用 UTF-8 安全截断 + “…” . */
void qh_text(s3_hd_canvas_t *c, const ui_font_t *font, const char *text,
             int x, int y, uint16_t color, uint8_t alpha, int tracking);
void qh_text_center(s3_hd_canvas_t *c, const ui_font_t *font, const char *text,
                    int cx, int y, uint16_t color, uint8_t alpha, int tracking);
void qh_text_right(s3_hd_canvas_t *c, const ui_font_t *font, const char *text,
                   int right, int y, uint16_t color, uint8_t alpha, int tracking);
void qh_text_ellipsis(s3_hd_canvas_t *c, const ui_font_t *font, const char *text,
                      int x, int y, int max_w, uint16_t color, uint8_t alpha,
                      int tracking);

/* 动态文本（曲名/歌手/米家设备名）：固件侧注册 LVGL 全字库回调，主机预览
 * 未注册时退回内置点阵字库。这样 AirPlay 的任意中文曲名不会被截成 '?'。 */
typedef bool (*qh_dynamic_text_cb_t)(s3_hd_canvas_t *c, const char *text,
                                     int x, int y, int max_w, uint16_t color,
                                     uint8_t alpha, int px);
void qh_set_dynamic_text_cb(qh_dynamic_text_cb_t cb);
bool qh_text_dynamic(s3_hd_canvas_t *c, const char *text, int x, int y,
                     int max_w, uint16_t color, uint8_t alpha, int px);

/* 控件：开关 36×20（中心给定），滑条热区 w×40（轨道内缩 10）。 */
void qh_switch(s3_hd_canvas_t *c, int x, int y, bool on, uint8_t alpha);
void qh_slider(s3_hd_canvas_t *c, int x, int y, int w, int value,
               bool auto_fill, bool dragging);
int qh_slider_value(int x, int w, int px);

/* 图标：均按给定左上角与边长绘制，颜色由调用方决定。 */
void qh_icon_sun(s3_hd_canvas_t *c, int x, int y, int size, uint16_t color, uint8_t alpha);
void qh_icon_speaker(s3_hd_canvas_t *c, int x, int y, int size, uint16_t color, uint8_t alpha);
void qh_icon_plate(s3_hd_canvas_t *c, int x, int y, int size, uint16_t color, uint8_t alpha);
void qh_icon_tune(s3_hd_canvas_t *c, int x, int y, int size, uint16_t color, uint8_t alpha);
void qh_icon_lamp(s3_hd_canvas_t *c, int x, int y, int size, uint16_t color, uint8_t alpha);
void qh_icon_device(s3_hd_canvas_t *c, int x, int y, int size, const char *type,
                    uint16_t color, uint8_t alpha);
void qh_icon_chevron(s3_hd_canvas_t *c, int x, int y, int size, bool left,
                     uint16_t color, uint8_t alpha);
void qh_icon_transport(s3_hd_canvas_t *c, int cx, int cy, int kind, bool playing,
                       uint16_t color, uint8_t alpha);

/* 图标底：30×30 / 28×28 的浅蓝瓷片。 */
void qh_icon_box(s3_hd_canvas_t *c, int x, int y, int size, int radius, bool dim);

/* 青花莲纹盘：album 120×120 与背景装饰共用；纯线条，不占 Flash。 */
void qh_lotus(s3_hd_canvas_t *c, int cx, int cy, int radius, uint16_t color, uint8_t alpha);

#ifdef __cplusplus
}
#endif
