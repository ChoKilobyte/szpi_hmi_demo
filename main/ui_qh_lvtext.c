#include "ui_qh_lvtext.h"

#include <stdint.h>
#include <string.h>

#include "lvgl.h"
#include "s3_hd_render.h"
#include "ui_fonts.h"
#include "ui_qh_draw.h"

#define QH_LVTEXT_MAX_CP 128

static int decode_utf8(const char **cursor, uint32_t *cp)
{
    const unsigned char *s = (const unsigned char *)*cursor;
    if (s[0] < 0x80) {
        *cp = s[0];
        *cursor += 1;
        return 1;
    }
    if ((s[0] & 0xE0) == 0xC0 && s[1]) {
        *cp = ((uint32_t)(s[0] & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
        *cursor += 2;
        return 2;
    }
    if ((s[0] & 0xF0) == 0xE0 && s[1] && s[2]) {
        *cp = ((uint32_t)(s[0] & 0x0F) << 12) |
              ((uint32_t)(s[1] & 0x3F) << 6) | (uint32_t)(s[2] & 0x3F);
        *cursor += 3;
        return 3;
    }
    if ((s[0] & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        *cp = ((uint32_t)(s[0] & 0x07) << 18) |
              ((uint32_t)(s[1] & 0x3F) << 12) |
              ((uint32_t)(s[2] & 0x3F) << 6) | (uint32_t)(s[3] & 0x3F);
        *cursor += 4;
        return 4;
    }
    *cp = '?';
    *cursor += 1;
    return 1;
}

/* UI_FONT_18 与兜底 alipuhui20 的名义字号；line_height 含行距，不能拿来缩放。 */
static int nominal_px(const lv_font_t *font)
{
    return font == &font_alipuhui20 ? 20 : 18;
}

static int scaled_for(const lv_font_t *font, int v, int px)
{
    int src = nominal_px(font);
    int out = (v * px + src / 2) / src;
    return out;
}

static bool glyph_of(const lv_font_t *font, uint32_t cp, lv_font_glyph_dsc_t *d)
{
    if (!lv_font_get_glyph_dsc(font, d, cp, 0)) return false;
    if (d->is_placeholder) {
        if (cp == '?') return false;
        return lv_font_get_glyph_dsc(font, d, '?', 0) && !d->is_placeholder;
    }
    return true;
}

static int cp_advance(const lv_font_t *font, uint32_t cp, int px)
{
    lv_font_glyph_dsc_t d;
    if (!glyph_of(font, cp, &d)) return px / 2 > 0 ? px / 2 : 1;
    const lv_font_t *resolved = d.resolved_font ? d.resolved_font : font;
    int adv = scaled_for(resolved, (int)d.adv_w, px);
    return adv > 0 ? adv : 1;
}

static void blend_glyph(s3_hd_canvas_t *c, const uint8_t *bmp, int box_w, int box_h,
                        int bpp, int dw, int dh, int x, int y,
                        uint16_t color, uint8_t alpha)
{
    if (bmp == NULL || box_w <= 0 || box_h <= 0 || dw <= 0 || dh <= 0) return;
    int stride = (box_w * bpp + 7) / 8;
    uint8_t r = (uint8_t)(((color >> 11) & 0x1F) * 255 / 31);
    uint8_t g = (uint8_t)(((color >> 5) & 0x3F) * 255 / 63);
    uint8_t b = (uint8_t)((color & 0x1F) * 255 / 31);

    for (int dy = 0; dy < dh; dy++) {
        int sy = dy * box_h / dh;
        const uint8_t *row = bmp + (size_t)sy * (size_t)stride;
        for (int dx = 0; dx < dw; dx++) {
            int sx = dx * box_w / dw;
            uint8_t a = 0;
            if (bpp == 1) {
                a = (row[sx >> 3] & (uint8_t)(0x80u >> (sx & 7))) ? 255 : 0;
            } else if (bpp == 2) {
                int shift = 6 - (sx & 3) * 2;
                a = (uint8_t)(((row[sx >> 2] >> shift) & 0x03) * 85);
            } else if (bpp == 4) {
                int shift = (sx & 1) ? 0 : 4;
                a = (uint8_t)(((row[sx >> 1] >> shift) & 0x0F) * 17);
            } else if (bpp == 8) {
                a = row[sx];
            }
            if (!a) continue;
            uint8_t blend = (uint8_t)((a * alpha) / 255u);
            if (blend) s3_hd_blend_px(c, x + dx, y + dy, r, g, b, blend);
        }
    }
}

static bool draw_cb(s3_hd_canvas_t *c, const char *text, int x, int y, int max_w,
                    uint16_t color, uint8_t alpha, int px)
{
    if (c == NULL || text == NULL || text[0] == '\0') return false;
    const lv_font_t *font = ui_font_cn();
    if (font == NULL || font->line_height <= 0) return false;
    if (px < 6) px = 10;

    uint32_t cps[QH_LVTEXT_MAX_CP];
    int n = 0;
    const char *cur = text;
    while (*cur && n < QH_LVTEXT_MAX_CP) {
        decode_utf8(&cur, &cps[n]);
        n++;
    }

    int total = 0;
    for (int i = 0; i < n; i++) total += cp_advance(font, cps[i], px);

    int draw_n = n;
    bool ellipsis = false;
    if (max_w > 0 && total > max_w) {
        int ell_w = cp_advance(font, 0x2026, px);
        int used = 0;
        draw_n = 0;
        for (int i = 0; i < n; i++) {
            int adv = cp_advance(font, cps[i], px);
            if (used + adv + ell_w > max_w) break;
            used += adv;
            draw_n++;
        }
        ellipsis = true;
    }

    int pen = x;
    for (int i = 0; i < draw_n; i++) {
        lv_font_glyph_dsc_t d;
        uint32_t cp = cps[i];
        if (!glyph_of(font, cp, &d)) {
            if (!glyph_of(font, '?', &d)) continue;
            cp = '?';
        }
        const lv_font_t *resolved = d.resolved_font ? d.resolved_font : font;
        const uint8_t *bmp = (d.box_w && d.box_h) ? lv_font_get_glyph_bitmap(resolved, cp) : NULL;
        if (bmp) {
            int src_line = resolved->line_height;
            int top = (src_line - resolved->base_line) - d.box_h - d.ofs_y;
            int gx = pen + scaled_for(resolved, d.ofs_x, px);
            int gy = y + scaled_for(resolved, top, px);
            int dw = scaled_for(resolved, d.box_w, px);
            int dh = scaled_for(resolved, d.box_h, px);
            blend_glyph(c, bmp, d.box_w, d.box_h, d.bpp, dw, dh, gx, gy, color, alpha);
        }
        pen += cp_advance(font, cp, px);
    }

    if (ellipsis) {
        lv_font_glyph_dsc_t d;
        if (glyph_of(font, 0x2026, &d)) {
            const lv_font_t *resolved = d.resolved_font ? d.resolved_font : font;
            const uint8_t *bmp = lv_font_get_glyph_bitmap(resolved, 0x2026);
            if (bmp) {
                int src_line = resolved->line_height;
                int top = (src_line - resolved->base_line) - d.box_h - d.ofs_y;
                int gx = pen + scaled_for(resolved, d.ofs_x, px);
                int gy = y + scaled_for(resolved, top, px);
                int dw = scaled_for(resolved, d.box_w, px);
                int dh = scaled_for(resolved, d.box_h, px);
                blend_glyph(c, bmp, d.box_w, d.box_h, d.bpp, dw, dh, gx, gy, color, alpha);
            }
        }
    }
    return true;
}

void ui_qh_lvtext_register(void)
{
    qh_set_dynamic_text_cb(draw_cb);
}
