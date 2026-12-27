#pragma once

/*
 * ui_bitmap_font —— 青花四页静态标签用的 4bpp 点阵字库（CJK + ASCII）
 *
 * 5x7 ASCII 字模无法排出 8–18px 中文；本模块把 UI 源码里的静态中文按
 * Noto Sans CJK SC（Black/Medium）在构建前栅格化成 4bpp alpha 点阵，
 * 运行时只做查表 + alpha 混合，不依赖 LVGL、不占堆内存。
 * 曲名/设备名等运行时任意中文由 ui_qh_lvtext 走已加载的 18px 全字库。
 * 数据由 tools/gen_bitmap_font_bin.py 生成 bitmap_font.bin，存放于 LittleFS 资源 bank，
 * 启动时加载到 PSRAM，不再编译进固件。
 */

#include <stdint.h>
#include <stdbool.h>

#include "s3_hd_render.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t cp;           /* Unicode 码点 */
    uint8_t w;             /* 墨迹宽（像素） */
    uint8_t h;             /* 墨迹高（像素） */
    int8_t xoff;           /* 相对文本原点的水平偏移 */
    int8_t yoff;           /* 相对文本原点的垂直偏移 */
    uint8_t advance;       /* 步进宽度（像素） */
    const uint8_t *bitmap; /* 4bpp，行内高半字节在前；空白字形为 NULL */
} ui_glyph_t;

typedef struct {
    uint8_t size;          /* 名义字号 */
    uint8_t line_h;        /* 行高 */
    uint16_t count;
    const ui_glyph_t *glyphs; /* 按码点升序 */
} ui_font_t;

extern ui_font_t ui_font_18_black;   /* Hero 名称 / 页面标题 / 关键数值 */
extern ui_font_t ui_font_10_medium;  /* 正文 / 标签 / CTA */
extern ui_font_t ui_font_8_medium;   /* 眉标 / 微型标签 */

/* 从当前活动 LittleFS bank 加载 bitmap_font.bin 到 PSRAM（建页前调用）。 */
int ui_bitmap_font_load(void);
bool ui_bitmap_font_ready(void);

/* 文本宽度（含 tracking；tracking 为每个字符后的额外像素）。
 * UTF-8 输入；未知码点按 '?' 宽度计。 */
int ui_font_text_width(const ui_font_t *font, const char *text, int tracking);

/* 在 (x, y) 处绘制一行文本；y 为行顶（不是基线）。
 * color 为 RGB565，alpha 为整体不透明度（0–255）。 */
void ui_font_draw_text(s3_hd_canvas_t *c, const ui_font_t *font, const char *text,
                       int x, int y, uint16_t color, uint8_t alpha, int tracking);

/* 以 cx 水平居中绘制。 */
void ui_font_draw_text_center(s3_hd_canvas_t *c, const ui_font_t *font, const char *text,
                              int cx, int y, uint16_t color, uint8_t alpha, int tracking);

#ifdef __cplusplus
}
#endif
