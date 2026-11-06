/*
 * [Input] 320x240 RGB565 帧缓冲、绘制参数、.p4i 资源（P4I1/P4I2）。
 * [Output] 纯软件绘制原语、5x7 字模、整块拷贝、最近邻缩放、.p4i 贴图。
 * [Pos] HachimoDock（ESP32-P4）渲染内核的 ESP32-S3 软件移植层。
 *       原 PPA 缩放改为 s3_hd_blit_scaled()，硬件 JPEG 背景改为 .p4i，
 *       不含 H.264 / MIPI-DSI / esp_codec_dev，也不引用 LVGL。
 * [Sync] 上游 pet_p4_renderer.c 的绘制原语若变化，同步本文件与自检。
 */

#include "s3_hd_render.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* .p4i 解码器按任务要求原样迁入（与上游 sha256 一致）。上游头文件是压缩
 * 风格，GCC 15 的 -Werror=misleading-indentation 会对其误报；只在包含处
 * 局部关闭，不改动头文件本身。 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmisleading-indentation"
#include "pet_p4_image.h"
#pragma GCC diagnostic pop

/* ------------------------------ 画布与裁剪 ------------------------------ */

bool s3_hd_canvas_init(s3_hd_canvas_t *c, uint16_t *fb, int width, int height, int stride)
{
    if (!c) {
        return false;
    }
    memset(c, 0, sizeof(*c));
    if (!fb || width <= 0 || height <= 0 || stride < width) {
        return false;
    }
    c->fb = fb;
    c->width = width;
    c->height = height;
    c->stride = stride;
    s3_hd_canvas_clear_clip(c);
    return true;
}

void s3_hd_canvas_set_clip(s3_hd_canvas_t *c, int x, int y, int w, int h)
{
    if (!c) {
        return;
    }
    long long x0 = x;
    long long y0 = y;
    long long x1 = (long long)x + w;
    long long y1 = (long long)y + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > c->width) x1 = c->width;
    if (y1 > c->height) y1 = c->height;
    c->clip_on = true;
    c->clip_x0 = (int)x0;
    c->clip_y0 = (int)y0;
    c->clip_x1 = (int)(x1 > x0 ? x1 : x0);
    c->clip_y1 = (int)(y1 > y0 ? y1 : y0);
}

void s3_hd_canvas_clear_clip(s3_hd_canvas_t *c)
{
    if (!c) {
        return;
    }
    c->clip_on = false;
    c->clip_x0 = 0;
    c->clip_y0 = 0;
    c->clip_x1 = c->width;
    c->clip_y1 = c->height;
}

/* 求矩形与画布/裁剪区的交集（右/下开区间）。空交集返回 false。 */
static bool canvas_clip_span(const s3_hd_canvas_t *c, int x, int y, int w, int h,
                             int *out_x0, int *out_y0, int *out_x1, int *out_y1)
{
    if (!c || !c->fb || w <= 0 || h <= 0) {
        return false;
    }
    long long x0 = x;
    long long y0 = y;
    long long x1 = (long long)x + w;
    long long y1 = (long long)y + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > c->width) x1 = c->width;
    if (y1 > c->height) y1 = c->height;
    if (c->clip_on) {
        if (x0 < c->clip_x0) x0 = c->clip_x0;
        if (y0 < c->clip_y0) y0 = c->clip_y0;
        if (x1 > c->clip_x1) x1 = c->clip_x1;
        if (y1 > c->clip_y1) y1 = c->clip_y1;
    }
    if (x0 >= x1 || y0 >= y1) {
        return false;
    }
    *out_x0 = (int)x0;
    *out_y0 = (int)y0;
    *out_x1 = (int)x1;
    *out_y1 = (int)y1;
    return true;
}

static inline bool canvas_contains(const s3_hd_canvas_t *c, int x, int y)
{
    if (!c || !c->fb || x < 0 || y < 0 || x >= c->width || y >= c->height) {
        return false;
    }
    if (!c->clip_on) {
        return true;
    }
    return x >= c->clip_x0 && y >= c->clip_y0 && x < c->clip_x1 && y < c->clip_y1;
}

/* -------------------------------- 颜色混合 ------------------------------- */

static inline void rgb565_unpack(uint16_t color, uint8_t *r, uint8_t *g, uint8_t *b)
{
    *r = (uint8_t)(((color >> 11) & 0x1F) * 255 / 31);
    *g = (uint8_t)(((color >> 5) & 0x3F) * 255 / 63);
    *b = (uint8_t)((color & 0x1F) * 255 / 31);
}

/* 与上游 blend_rgb565() 完全一致：8 位通道混合后再量化到 565。 */
static uint16_t blend_rgb565(uint16_t dst, uint8_t r, uint8_t g, uint8_t b, uint8_t alpha)
{
    uint8_t dr = (uint8_t)(((dst >> 11) & 0x1F) * 255 / 31);
    uint8_t dg = (uint8_t)(((dst >> 5) & 0x3F) * 255 / 63);
    uint8_t db = (uint8_t)((dst & 0x1F) * 255 / 31);
    uint8_t nr = (uint8_t)((r * alpha + dr * (255 - alpha)) / 255);
    uint8_t ng = (uint8_t)((g * alpha + dg * (255 - alpha)) / 255);
    uint8_t nb = (uint8_t)((b * alpha + db * (255 - alpha)) / 255);
    return s3_hd_rgb565(nr, ng, nb);
}

/* 常量 alpha 的 128 字节查表（移植自 pet_p4_rgb565_blend.h）。
 * 大面积半透明填充只做移位/查表，避免每像素 6 次除法。 */
typedef struct {
    uint8_t red[32];
    uint8_t green[64];
    uint8_t blue[32];
} blend_lut_t;

static void blend_lut_prepare(blend_lut_t *table, uint8_t r, uint8_t g, uint8_t b, uint8_t alpha)
{
    for (unsigned i = 0; i < 64; i++) {
        unsigned dst = i * 255 / 63;
        table->green[i] = (uint8_t)(((g * alpha + dst * (255 - alpha)) / 255) >> 2);
        if (i < 32) {
            dst = i * 255 / 31;
            table->red[i] = (uint8_t)(((r * alpha + dst * (255 - alpha)) / 255) >> 3);
            table->blue[i] = (uint8_t)(((b * alpha + dst * (255 - alpha)) / 255) >> 3);
        }
    }
}

static inline uint16_t blend_lut_apply(const blend_lut_t *table, uint16_t pixel)
{
    return (uint16_t)((table->red[pixel >> 11] << 11) |
                      (table->green[(pixel >> 5) & 63] << 5) |
                      table->blue[pixel & 31]);
}

/* --------------------------------- 像素 ---------------------------------- */

void s3_hd_put_px(s3_hd_canvas_t *c, int x, int y, uint16_t color)
{
    if (!canvas_contains(c, x, y)) {
        return;
    }
    c->fb[(size_t)y * (size_t)c->stride + (size_t)x] = color;
}

void s3_hd_blend_px(s3_hd_canvas_t *c, int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t alpha)
{
    if (!alpha || !canvas_contains(c, x, y)) {
        return;
    }
    uint16_t *px = &c->fb[(size_t)y * (size_t)c->stride + (size_t)x];
    if (alpha == 255) {
        *px = s3_hd_rgb565(r, g, b);
        return;
    }
    *px = blend_rgb565(*px, r, g, b, alpha);
}

/* --------------------------------- 不透明 -------------------------------- */

void s3_hd_fill_rect(s3_hd_canvas_t *c, int x, int y, int w, int h, uint16_t color)
{
    int x0, y0, x1, y1;
    if (!canvas_clip_span(c, x, y, w, h, &x0, &y0, &x1, &y1)) {
        return;
    }
    for (int yy = y0; yy < y1; yy++) {
        uint16_t *row = c->fb + (size_t)yy * (size_t)c->stride;
        for (int xx = x0; xx < x1; xx++) {
            row[xx] = color;
        }
    }
}

void s3_hd_fill_ellipse(s3_hd_canvas_t *c, int cx, int cy, int rx, int ry, uint16_t color)
{
    if (!c || rx < 0 || ry < 0) {
        return;
    }
    if (!rx || !ry) {
        s3_hd_fill_rect(c, cx - rx, cy - ry, rx * 2 + 1, ry * 2 + 1, color);
        return;
    }
    long long rx2 = (long long)rx * rx;
    long long ry2 = (long long)ry * ry;
    long long limit = rx2 * ry2;
    for (int dy = -ry; dy <= ry; dy++) {
        for (int dx = -rx; dx <= rx; dx++) {
            if ((long long)dx * dx * ry2 + (long long)dy * dy * rx2 <= limit) {
                s3_hd_put_px(c, cx + dx, cy + dy, color);
            }
        }
    }
}

void s3_hd_fill_round_rect(s3_hd_canvas_t *c, int x, int y, int w, int h, int radius, uint16_t color)
{
    if (!c || !c->fb || w <= 0 || h <= 0) {
        return;
    }
    if (radius < 0) {
        radius = 0;
    }
    if (radius > w / 2) {
        radius = w / 2;
    }
    if (radius > h / 2) {
        radius = h / 2;
    }
    if (!radius) {
        s3_hd_fill_rect(c, x, y, w, h, color);
        return;
    }
    /* 与上游同序：两条矩形 + 四角椭圆。 */
    s3_hd_fill_rect(c, x + radius, y, w - radius * 2, h, color);
    s3_hd_fill_rect(c, x, y + radius, w, h - radius * 2, color);
    s3_hd_fill_ellipse(c, x + radius, y + radius, radius, radius, color);
    s3_hd_fill_ellipse(c, x + w - radius - 1, y + radius, radius, radius, color);
    s3_hd_fill_ellipse(c, x + radius, y + h - radius - 1, radius, radius, color);
    s3_hd_fill_ellipse(c, x + w - radius - 1, y + h - radius - 1, radius, radius, color);
}

void s3_hd_draw_line(s3_hd_canvas_t *c, int x0, int y0, int x1, int y1, uint16_t color)
{
    int dx = abs(x1 - x0);
    int sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0);
    int sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        s3_hd_put_px(c, x0, y0, color);
        if (x0 == x1 && y0 == y1) {
            break;
        }
        int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

/* --------------------------------- 半透明 -------------------------------- */

void s3_hd_blend_rect(s3_hd_canvas_t *c, int x, int y, int w, int h,
                      uint8_t r, uint8_t g, uint8_t b, uint8_t alpha)
{
    int x0, y0, x1, y1;
    if (!alpha || !canvas_clip_span(c, x, y, w, h, &x0, &y0, &x1, &y1)) {
        return;
    }
    if (alpha == 255) {
        s3_hd_fill_rect(c, x0, y0, x1 - x0, y1 - y0, s3_hd_rgb565(r, g, b));
        return;
    }
    blend_lut_t lut;
    blend_lut_prepare(&lut, r, g, b, alpha);
    for (int yy = y0; yy < y1; yy++) {
        uint16_t *row = c->fb + (size_t)yy * (size_t)c->stride;
        for (int xx = x0; xx < x1; xx++) {
            row[xx] = blend_lut_apply(&lut, row[xx]);
        }
    }
}

void s3_hd_blend_ellipse(s3_hd_canvas_t *c, int cx, int cy, int rx, int ry,
                         uint8_t r, uint8_t g, uint8_t b, uint8_t alpha)
{
    if (!c || !alpha || rx < 0 || ry < 0) {
        return;
    }
    if (!rx || !ry) {
        s3_hd_blend_rect(c, cx - rx, cy - ry, rx * 2 + 1, ry * 2 + 1, r, g, b, alpha);
        return;
    }
    long long rx2 = (long long)rx * rx;
    long long ry2 = (long long)ry * ry;
    long long limit = rx2 * ry2;
    for (int dy = -ry; dy <= ry; dy++) {
        for (int dx = -rx; dx <= rx; dx++) {
            if ((long long)dx * dx * ry2 + (long long)dy * dy * rx2 <= limit) {
                s3_hd_blend_px(c, cx + dx, cy + dy, r, g, b, alpha);
            }
        }
    }
}

void s3_hd_blend_round_rect(s3_hd_canvas_t *c, int x, int y, int w, int h, int radius,
                            uint8_t r, uint8_t g, uint8_t b, uint8_t alpha)
{
    if (!c || !c->fb || w <= 0 || h <= 0 || !alpha) {
        return;
    }
    if (radius < 0) {
        radius = 0;
    }
    if (radius > w / 2) {
        radius = w / 2;
    }
    if (radius > h / 2) {
        radius = h / 2;
    }
    if (!radius) {
        s3_hd_blend_rect(c, x, y, w, h, r, g, b, alpha);
        return;
    }
    int x0, y0, x1, y1;
    if (!canvas_clip_span(c, x, y, w, h, &x0, &y0, &x1, &y1)) {
        return;
    }
    /* alpha 合成不满足幂等：每个目标像素只覆盖一次。
     * 直边无需开方，只有四个圆角区域计算距离覆盖度。 */
    for (int yy = y0; yy < y1; yy++) {
        float dy = fmaxf(0.0f, fabsf((float)yy + 0.5f - ((float)y + (float)h * 0.5f)) -
                                 ((float)h * 0.5f - (float)radius));
        for (int xx = x0; xx < x1; xx++) {
            float dx = fmaxf(0.0f, fabsf((float)xx + 0.5f - ((float)x + (float)w * 0.5f)) -
                                     ((float)w * 0.5f - (float)radius));
            float coverage = (dx > 0.0f && dy > 0.0f)
                                 ? fminf(1.0f, fmaxf(0.0f, (float)radius + 0.5f -
                                                              sqrtf(dx * dx + dy * dy)))
                                 : 1.0f;
            uint8_t a = (uint8_t)((float)alpha * coverage);
            if (a) {
                s3_hd_blend_px(c, xx, yy, r, g, b, a);
            }
        }
    }
}

/* --------------------------------- 5x7 字模 ------------------------------ */

/* 96 个 ASCII 字形（32..127），每字形 5 列、每列 7 位，移植自上游 font5x7()。 */
static const uint8_t *font5x7(char ch)
{
    static const uint8_t glyphs[96][5] = {
        {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5f,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},{0x14,0x7f,0x14,0x7f,0x14},
        {0x24,0x2a,0x7f,0x2a,0x12},{0x23,0x13,0x08,0x64,0x62},{0x36,0x49,0x55,0x22,0x50},{0x00,0x05,0x03,0x00,0x00},
        {0x00,0x1c,0x22,0x41,0x00},{0x00,0x41,0x22,0x1c,0x00},{0x14,0x08,0x3e,0x08,0x14},{0x08,0x08,0x3e,0x08,0x08},
        {0x00,0x50,0x30,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x60,0x60,0x00,0x00},{0x20,0x10,0x08,0x04,0x02},
        {0x3e,0x51,0x49,0x45,0x3e},{0x00,0x42,0x7f,0x40,0x00},{0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4b,0x31},
        {0x18,0x14,0x12,0x7f,0x10},{0x27,0x45,0x45,0x45,0x39},{0x3c,0x4a,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},
        {0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1e},{0x00,0x36,0x36,0x00,0x00},{0x00,0x56,0x36,0x00,0x00},
        {0x08,0x14,0x22,0x41,0x00},{0x14,0x14,0x14,0x14,0x14},{0x00,0x41,0x22,0x14,0x08},{0x02,0x01,0x51,0x09,0x06},
        {0x32,0x49,0x79,0x41,0x3e},{0x7e,0x11,0x11,0x11,0x7e},{0x7f,0x49,0x49,0x49,0x36},{0x3e,0x41,0x41,0x41,0x22},
        {0x7f,0x41,0x41,0x22,0x1c},{0x7f,0x49,0x49,0x49,0x41},{0x7f,0x09,0x09,0x09,0x01},{0x3e,0x41,0x49,0x49,0x7a},
        {0x7f,0x08,0x08,0x08,0x7f},{0x00,0x41,0x7f,0x41,0x00},{0x20,0x40,0x41,0x3f,0x01},{0x7f,0x08,0x14,0x22,0x41},
        {0x7f,0x40,0x40,0x40,0x40},{0x7f,0x02,0x0c,0x02,0x7f},{0x7f,0x04,0x08,0x10,0x7f},{0x3e,0x41,0x41,0x41,0x3e},
        {0x7f,0x09,0x09,0x09,0x06},{0x3e,0x41,0x51,0x21,0x5e},{0x7f,0x09,0x19,0x29,0x46},{0x46,0x49,0x49,0x49,0x31},
        {0x01,0x01,0x7f,0x01,0x01},{0x3f,0x40,0x40,0x40,0x3f},{0x1f,0x20,0x40,0x20,0x1f},{0x3f,0x40,0x38,0x40,0x3f},
        {0x63,0x14,0x08,0x14,0x63},{0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43},{0x00,0x7f,0x41,0x41,0x00},
        {0x02,0x04,0x08,0x10,0x20},{0x00,0x41,0x41,0x7f,0x00},{0x04,0x02,0x01,0x02,0x04},{0x40,0x40,0x40,0x40,0x40},
        {0x00,0x01,0x02,0x04,0x00},{0x20,0x54,0x54,0x54,0x78},{0x7f,0x48,0x44,0x44,0x38},{0x38,0x44,0x44,0x44,0x20},
        {0x38,0x44,0x44,0x48,0x7f},{0x38,0x54,0x54,0x54,0x18},{0x08,0x7e,0x09,0x01,0x02},{0x0c,0x52,0x52,0x52,0x3e},
        {0x7f,0x08,0x04,0x04,0x78},{0x00,0x44,0x7d,0x40,0x00},{0x20,0x40,0x44,0x3d,0x00},{0x7f,0x10,0x28,0x44,0x00},
        {0x00,0x41,0x7f,0x40,0x00},{0x7c,0x04,0x18,0x04,0x78},{0x7c,0x08,0x04,0x04,0x78},{0x38,0x44,0x44,0x44,0x38},
        {0x7c,0x14,0x14,0x14,0x08},{0x08,0x14,0x14,0x18,0x7c},{0x7c,0x08,0x04,0x04,0x08},{0x48,0x54,0x54,0x54,0x20},
        {0x04,0x3f,0x44,0x40,0x20},{0x3c,0x40,0x40,0x20,0x7c},{0x1c,0x20,0x40,0x20,0x1c},{0x3c,0x40,0x30,0x40,0x3c},
        {0x44,0x28,0x10,0x28,0x44},{0x0c,0x50,0x50,0x50,0x3c},{0x44,0x64,0x54,0x4c,0x44},{0x00,0x08,0x36,0x41,0x00},
        {0x00,0x00,0x7f,0x00,0x00},{0x00,0x41,0x36,0x08,0x00},{0x08,0x04,0x08,0x10,0x08},{0x00,0x00,0x00,0x00,0x00}
    };
    unsigned char c = (unsigned char)ch;
    if (c < 32 || c > 127) {
        c = '?';
    }
    return glyphs[c - 32];
}

/* 与上游 utf8_next() 一致：非法序列按 '?' 前进 1 字节。 */
static uint32_t utf8_next(const char **cursor)
{
    const unsigned char *s = (const unsigned char *)*cursor;
    uint32_t cp;
    if (!s || !s[0]) {
        return 0;
    }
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

void s3_hd_draw_glyph5x7(s3_hd_canvas_t *c, int x, int y, char ch, uint16_t color, int scale)
{
    if (!c || scale < 1) {
        return;
    }
    const uint8_t *glyph = font5x7(ch);
    for (int col = 0; col < 5; col++) {
        uint8_t bits = glyph[col];
        for (int row = 0; row < 7; row++) {
            if ((bits >> row) & 1) {
                s3_hd_fill_rect(c, x + col * scale, y + row * scale, scale, scale, color);
            }
        }
    }
}

int s3_hd_text_width_5x7(const char *text, int scale)
{
    if (!text || !*text) {
        return 0;
    }
    if (scale < 1) {
        scale = 1;
    }
    int count = 0;
    const char *cursor = text;
    while (*cursor) {
        utf8_next(&cursor);
        count++;
    }
    return count ? (count * 6 - 1) * scale : 0;
}

int s3_hd_draw_text_5x7(s3_hd_canvas_t *c, const char *text, int x, int y,
                        uint16_t color, int scale)
{
    if (!c || !text || !*text) {
        return 0;
    }
    if (scale < 1) {
        scale = 1;
    }
    int cursor_x = x;
    const char *cursor = text;
    while (*cursor) {
        uint32_t cp = utf8_next(&cursor);
        s3_hd_draw_glyph5x7(c, cursor_x, y, cp >= 32 && cp < 128 ? (char)cp : '?', color, scale);
        cursor_x += 6 * scale;
    }
    return cursor_x - x - scale; /* 不含末尾 1 字符间距 */
}

const char *s3_hd_draw_text_line_vcenter(s3_hd_canvas_t *c, const char *text,
                                         int x, int box_y, int box_h, int max_px,
                                         uint16_t color, int scale, bool ellipsis)
{
    if (!c || !text) {
        return text;
    }
    if (scale < 1) {
        scale = 1;
    }
    const int advance = 6 * scale;
    const int glyph_w = 5 * scale;
    const int text_y = box_y + (box_h - 7 * scale) / 2;
    const char *cursor = text;
    int drawn = 0;
    bool truncated = false;

    /* 省略号宽度（"..." 三个点的墨迹宽）。启用 ellipsis 时必须预留，
     * 否则截断判断先于省略号判断成立，"..." 永远画不出来（P0 审计 M1）。 */
    const int dots_w = 3 * advance - scale;
    const int limit = (ellipsis && max_px > dots_w) ? max_px - dots_w : max_px;

    while (*cursor) {
        const char *next = cursor;
        uint32_t cp = utf8_next(&next);
        if (limit > 0 && drawn + glyph_w > limit) {
            truncated = true;
            break;
        }
        s3_hd_draw_glyph5x7(c, x + drawn, text_y,
                            (cp >= 32 && cp < 128) ? (char)cp : '?', color, scale);
        drawn += advance;
        cursor = next;
    }

    if (truncated && ellipsis && (max_px <= 0 || drawn + dots_w <= max_px)) {
        for (int i = 0; i < 3; i++) {
            s3_hd_draw_glyph5x7(c, x + drawn + i * advance, text_y, '.', color, scale);
        }
    }
    /* 注意：若 limit 小于一个字符宽，本函数不前进（返回原 text 指针），
     * 调用方必须检测无进展，避免死循环。 */
    return cursor;
}

/* ------------------------------- 拷贝与缩放 ------------------------------ */

void s3_hd_blit(uint16_t *dst, int dst_w, int dst_h,
                const uint16_t *src, int src_w, int src_h,
                int dx, int dy)
{
    if (!dst || !src || dst_w <= 0 || dst_h <= 0 || src_w <= 0 || src_h <= 0) {
        return;
    }
    long long x0 = dx;
    long long y0 = dy;
    long long x1 = (long long)dx + src_w;
    long long y1 = (long long)dy + src_h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > dst_w) x1 = dst_w;
    if (y1 > dst_h) y1 = dst_h;
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    int sx = (int)(x0 - dx);
    int sy = (int)(y0 - dy);
    size_t count = (size_t)(x1 - x0) * sizeof(uint16_t);
    for (int row = 0; row < (int)(y1 - y0); row++) {
        memcpy(dst + (size_t)(y0 + row) * (size_t)dst_w + (size_t)x0,
               src + (size_t)(sy + row) * (size_t)src_w + (size_t)sx,
               count);
    }
}

/* 16.16 定点采样，取像素中心：sx = (x + 0.5) * src_w / dw。 */
static int64_t scale_step(int src, int dst)
{
    int64_t step = ((int64_t)src << 16) / dst;
    return step > 0 ? step : 1;
}

static int64_t scale_origin(int offset, int src, int dst, int64_t step)
{
    return ((int64_t)offset * src << 16) / dst + step / 2;
}

void s3_hd_blit_scaled(uint16_t *dst, int dst_w, int dst_h,
                       const uint16_t *src, int src_w, int src_h,
                       int dx, int dy, int dw, int dh)
{
    if (!dst || !src || dst_w <= 0 || dst_h <= 0 ||
        src_w <= 0 || src_h <= 0 || dw <= 0 || dh <= 0) {
        return;
    }
    long long x0 = dx;
    long long y0 = dy;
    long long x1 = (long long)dx + dw;
    long long y1 = (long long)dy + dh;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > dst_w) x1 = dst_w;
    if (y1 > dst_h) y1 = dst_h;
    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    const int64_t step_x = scale_step(src_w, dw);
    const int64_t step_y = scale_step(src_h, dh);
    int64_t sy_fixed = scale_origin((int)(y0 - dy), src_h, dh, step_y);

    for (int y = (int)y0; y < (int)y1; y++) {
        int sy = (int)(sy_fixed >> 16);
        if (sy >= src_h) {
            sy = src_h - 1;
        }
        const uint16_t *src_row = src + (size_t)sy * (size_t)src_w;
        uint16_t *dst_row = dst + (size_t)y * (size_t)dst_w;
        int64_t sx_fixed = scale_origin((int)(x0 - dx), src_w, dw, step_x);
        for (int x = (int)x0; x < (int)x1; x++) {
            int sx = (int)(sx_fixed >> 16);
            if (sx >= src_w) {
                sx = src_w - 1;
            }
            dst_row[x] = src_row[sx];
            sx_fixed += step_x;
        }
        sy_fixed += step_y;
    }
}

/* --------------------------------- .p4i ---------------------------------- */

bool s3_hd_p4i_info(const uint8_t *data, size_t size, s3_hd_p4i_info_t *out)
{
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    /* P4J1 是 P4 的硬件 JPEG 背景，S3 侧统一改用 .p4i。 */
    if (!data || pet_image_jpeg(data, size) || !pet_image_decode(data, size, NULL, 0)) {
        return false;
    }
    int width;
    int height;
    if (data[3] == '1') {
        width = data[4];
        height = data[5];
    } else {
        width = (int)data[4] | ((int)data[5] << 8);
        height = (int)data[6] | ((int)data[7] << 8);
    }
    if (width <= 0 || height <= 0) {
        return false;
    }
    const uint8_t *palette = data + 12; /* 12 字节头 + 256 * RGBA */
    for (int i = 0; i < 256; i++) {
        const uint8_t *p = palette + (size_t)i * 4;
        out->palette[i] = s3_hd_rgb565(p[0], p[1], p[2]);
        out->alpha[i] = p[3];
    }
    out->width = width;
    out->height = height;
    return true;
}

bool s3_hd_draw_p4i(s3_hd_canvas_t *c, const uint8_t *data, size_t size,
                    uint8_t *indices, size_t capacity,
                    int dx, int dy, int dw, int dh)
{
    if (!c || !c->fb || !indices) {
        return false;
    }
    s3_hd_p4i_info_t info;
    if (!s3_hd_p4i_info(data, size, &info)) {
        return false;
    }
    size_t count = (size_t)info.width * (size_t)info.height;
    if (capacity < count || !pet_image_decode(data, size, indices, capacity)) {
        return false;
    }
    if (dw <= 0) {
        dw = info.width;
    }
    if (dh <= 0) {
        dh = info.height;
    }

    int x0, y0, x1, y1;
    if (!canvas_clip_span(c, dx, dy, dw, dh, &x0, &y0, &x1, &y1)) {
        return true; /* 解码成功但完全在裁剪区外 */
    }

    const int64_t step_x = scale_step(info.width, dw);
    const int64_t step_y = scale_step(info.height, dh);
    int64_t sy_fixed = scale_origin(y0 - dy, info.height, dh, step_y);

    for (int y = y0; y < y1; y++) {
        int sy = (int)(sy_fixed >> 16);
        if (sy >= info.height) {
            sy = info.height - 1;
        }
        const uint8_t *src_row = indices + (size_t)sy * (size_t)info.width;
        int64_t sx_fixed = scale_origin(x0 - dx, info.width, dw, step_x);
        for (int x = x0; x < x1; x++) {
            int sx = (int)(sx_fixed >> 16);
            if (sx >= info.width) {
                sx = info.width - 1;
            }
            uint8_t palette_index = src_row[sx];
            uint8_t alpha = info.alpha[palette_index];
            if (alpha) {
                uint16_t color = info.palette[palette_index];
                if (alpha == 255) {
                    s3_hd_put_px(c, x, y, color);
                } else {
                    uint8_t r, g, b;
                    rgb565_unpack(color, &r, &g, &b);
                    s3_hd_blend_px(c, x, y, r, g, b, alpha);
                }
            }
            sx_fixed += step_x;
        }
        sy_fixed += step_y;
    }
    return true;
}
