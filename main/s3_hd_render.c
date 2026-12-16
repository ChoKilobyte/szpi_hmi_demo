/*
 * [Input] 320x240 RGB565 帧缓冲、绘制参数、.p4i 资源（P4I1/P4I2）。
 * [Output] 纯软件绘制原语、最近邻缩放、.p4i 贴图。
 * [Pos] HachimoDock（ESP32-P4）渲染内核的 ESP32-S3 软件移植层。
 *       原 PPA 缩放改为软件最近邻采样，硬件 JPEG 背景改为 .p4i，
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

/* ------------------------------- 缩放采样 ------------------------------ */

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

bool s3_hd_p4i_decode(const uint8_t *data, size_t size,
                      uint8_t *indices, size_t capacity)
{
    if (!data || !indices) {
        return false;
    }
    s3_hd_p4i_info_t info;
    if (!s3_hd_p4i_info(data, size, &info)) {
        return false;
    }
    size_t count = (size_t)info.width * (size_t)info.height;
    if (capacity < count) {
        return false;
    }
    return pet_image_decode(data, size, indices, capacity);
}

bool s3_hd_draw_p4i_prepared(s3_hd_canvas_t *c, const s3_hd_p4i_info_t *info,
                             const uint8_t *indices,
                             int dx, int dy, int dw, int dh)
{
    if (!c || !c->fb || !info || !indices || info->width <= 0 || info->height <= 0) {
        return false;
    }
    if (dw <= 0) {
        dw = info->width;
    }
    if (dh <= 0) {
        dh = info->height;
    }

    int x0, y0, x1, y1;
    if (!canvas_clip_span(c, dx, dy, dw, dh, &x0, &y0, &x1, &y1)) {
        return true; /* 完全在裁剪区外 */
    }

    const int64_t step_x = scale_step(info->width, dw);
    const int64_t step_y = scale_step(info->height, dh);
    int64_t sy_fixed = scale_origin(y0 - dy, info->height, dh, step_y);

    /* x0..x1 / y0..y1 已落在画布和裁剪区交集内，直接写行指针，
     * 避免逐像素 canvas_contains + 函数调用。 */
    for (int y = y0; y < y1; y++) {
        int sy = (int)(sy_fixed >> 16);
        if (sy >= info->height) {
            sy = info->height - 1;
        }
        const uint8_t *src_row = indices + (size_t)sy * (size_t)info->width;
        uint16_t *dst_row = c->fb + (size_t)y * (size_t)c->stride;
        int64_t sx_fixed = scale_origin(x0 - dx, info->width, dw, step_x);
        for (int x = x0; x < x1; x++) {
            int sx = (int)(sx_fixed >> 16);
            if (sx >= info->width) {
                sx = info->width - 1;
            }
            uint8_t palette_index = src_row[sx];
            uint8_t alpha = info->alpha[palette_index];
            if (alpha == 255) {
                dst_row[x] = info->palette[palette_index];
            } else if (alpha) {
                uint8_t r, g, b;
                rgb565_unpack(info->palette[palette_index], &r, &g, &b);
                dst_row[x] = blend_rgb565(dst_row[x], r, g, b, alpha);
            }
            sx_fixed += step_x;
        }
        sy_fixed += step_y;
    }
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
    return s3_hd_draw_p4i_prepared(c, &info, indices, dx, dy, dw, dh);
}
