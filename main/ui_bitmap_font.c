/*
 * [Input] UTF-8 文本、4bpp 点阵字库、RGB565 画布。
 * [Output] 单色文字的 alpha 混合绘制与宽度计算。
 * [Pos] 青花四页静态标签小字库运行时；数据在 ui_bitmap_font_data.c。
 */

#include "ui_bitmap_font.h"

#include <stddef.h>

static uint32_t utf8_next(const char **cursor)
{
    const unsigned char *s = (const unsigned char *)*cursor;
    uint32_t cp;
    if (s[0] < 0x80) {
        cp = s[0];
        *cursor += 1;
    } else if ((s[0] & 0xE0) == 0xC0 && s[1]) {
        cp = ((uint32_t)(s[0] & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
        *cursor += 2;
    } else if ((s[0] & 0xF0) == 0xE0 && s[1] && s[2]) {
        cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) |
             (uint32_t)(s[2] & 0x3F);
        *cursor += 3;
    } else if ((s[0] & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
             ((uint32_t)(s[2] & 0x3F) << 6) | (uint32_t)(s[3] & 0x3F);
        *cursor += 4;
    } else {
        cp = '?';
        *cursor += 1;
    }
    return cp;
}

static const ui_glyph_t *font_lookup(const ui_font_t *font, uint32_t cp)
{
    if (font == NULL || font->glyphs == NULL) {
        return NULL;
    }
    int lo = 0;
    int hi = (int)font->count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        uint32_t v = font->glyphs[mid].cp;
        if (v == cp) {
            return &font->glyphs[mid];
        }
        if (v < cp) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return NULL;
}

static const ui_glyph_t *font_glyph(const ui_font_t *font, uint32_t cp)
{
    const ui_glyph_t *g = font_lookup(font, cp);
    return g ? g : font_lookup(font, '?');
}

static void draw_glyph(s3_hd_canvas_t *c, const ui_glyph_t *g, int x, int y,
                       uint8_t cr, uint8_t cg, uint8_t cb, uint8_t alpha)
{
    if (g == NULL || g->bitmap == NULL || g->w == 0 || g->h == 0 || alpha == 0) {
        return;
    }
    const int stride = (g->w + 1) / 2;
    for (int row = 0; row < g->h; row++) {
        const uint8_t *line = g->bitmap + (size_t)row * (size_t)stride;
        for (int col = 0; col < g->w; col++) {
            uint8_t packed = line[col >> 1];
            uint8_t nibble = (col & 1) ? (packed & 0x0F) : (packed >> 4);
            if (!nibble) {
                continue;
            }
            uint8_t a = (uint8_t)((nibble * 17u * alpha) / 255u);
            if (!a) {
                continue;
            }
            int px = x + col;
            int py = y + row;
            if (a == 255) {
                s3_hd_put_px(c, px, py, s3_hd_rgb565(cr, cg, cb));
            } else {
                s3_hd_blend_px(c, px, py, cr, cg, cb, a);
            }
        }
    }
}

int ui_font_text_width(const ui_font_t *font, const char *text, int tracking)
{
    if (font == NULL || text == NULL || !*text) {
        return 0;
    }
    int width = 0;
    int count = 0;
    const char *cursor = text;
    while (*cursor) {
        uint32_t cp = utf8_next(&cursor);
        const ui_glyph_t *g = font_glyph(font, cp);
        width += g ? g->advance : font->size / 2;
        count++;
    }
    if (count > 1) {
        width += tracking * (count - 1);
    }
    return width;
}

void ui_font_draw_text(s3_hd_canvas_t *c, const ui_font_t *font, const char *text,
                       int x, int y, uint16_t color, uint8_t alpha, int tracking)
{
    if (c == NULL || font == NULL || text == NULL || !*text || alpha == 0) {
        return;
    }
    uint8_t cr = (uint8_t)(((color >> 11) & 0x1F) * 255 / 31);
    uint8_t cg = (uint8_t)(((color >> 5) & 0x3F) * 255 / 63);
    uint8_t cb = (uint8_t)((color & 0x1F) * 255 / 31);

    int cursor_x = x;
    const char *cursor = text;
    while (*cursor) {
        uint32_t cp = utf8_next(&cursor);
        const ui_glyph_t *g = font_glyph(font, cp);
        if (g) {
            draw_glyph(c, g, cursor_x + g->xoff, y + g->yoff, cr, cg, cb, alpha);
            cursor_x += g->advance + tracking;
        } else {
            cursor_x += font->size / 2 + tracking;
        }
    }
}

void ui_font_draw_text_center(s3_hd_canvas_t *c, const ui_font_t *font, const char *text,
                              int cx, int y, uint16_t color, uint8_t alpha, int tracking)
{
    int width = ui_font_text_width(font, text, tracking);
    ui_font_draw_text(c, font, text, cx - width / 2, y, color, alpha, tracking);
}
