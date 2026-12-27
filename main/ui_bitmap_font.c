/*
 * [Input] UTF-8 文本、4bpp 点阵字库、RGB565 画布。
 * [Output] 单色文字的 alpha 混合绘制与宽度计算。
 * [Pos] 青花四页静态标签小字库运行时；数据从 LittleFS bitmap_font.bin 读入 PSRAM，
 *       缺失/损坏时退回内嵌 ASCII 小字库（静态占位），绝不阻塞启动。
 */

#include "ui_bitmap_font.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "asset_io.h"
#include "asset_store.h"
#include "ui_bitmap_font_fallback.h"

static const char *TAG = "ui_bitmap_font";

#define BITMAP_FONT_MIN_BYTES      64U
#define BITMAP_FONT_MAX_BYTES      (1024U * 1024U)
#define BITMAP_FONT_IO_TIMEOUT_MS  4000
#define BITMAP_FONT_DIR_BYTES      (8U + 3U * 16U)
#define BITMAP_FONT_MAX_GLYPHS     4096U

ui_font_t ui_font_18_black  = {18, 25, 0, NULL};
ui_font_t ui_font_10_medium = {10, 15, 0, NULL};
ui_font_t ui_font_8_medium  = {8, 14, 0, NULL};

static bool s_ready;            /* 确实从 LittleFS 加载成功（OTA 首启自检用） */
static bool s_fallback_active;  /* 使用内嵌 ASCII 小字库 */
static bool s_load_done;
static const uint8_t *s_blob;   /* 字形位图指向它，必须保持存活 */
static bool s_blob_owned;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void free_glyphs(ui_glyph_t *g[3])
{
    for (int i = 0; i < 3; i++) {
        if (g[i]) {
            heap_caps_free(g[i]);
            g[i] = NULL;
        }
    }
}

/* 校验并解析 UIFB blob。只有全部 3 套字库都合法且分配成功后才一次性
 * 提交到全局 ui_font_*，失败不留下指向已释放内存的指针。 */
static int parse_bitmap_blob(const uint8_t *blob, size_t sz)
{
    if (!blob || sz < BITMAP_FONT_DIR_BYTES || memcmp(blob, "UIFB", 4) != 0 ||
        rd16(blob + 4) != 1 || rd16(blob + 6) != 3) {
        ESP_LOGE(TAG, "bitmap font header invalid (sz=%u)", (unsigned)sz);
        return -4;
    }

    ui_glyph_t *allocated[3] = {NULL, NULL, NULL};
    ui_font_t tmp[3] = {
        {18, 25, 0, NULL},
        {10, 15, 0, NULL},
        {8, 14, 0, NULL},
    };
    const uint8_t *dir = blob + 8;
    for (int fi = 0; fi < 3; fi++) {
        const uint8_t *e = dir + fi * 16;
        uint8_t fsize = e[0];
        uint8_t lh = e[1];
        uint32_t count = rd32(e + 4);
        uint32_t gofs = rd32(e + 8);
        uint32_t bofs = rd32(e + 12);
        if (fsize == 0 || fsize > 64 || lh == 0 || lh > 128) {
            ESP_LOGE(TAG, "bitmap font[%d] metadata invalid: size=%u line_h=%u",
                     fi, (unsigned)fsize, (unsigned)lh);
            free_glyphs(allocated);
            return -5;
        }
        if (count == 0 || count > BITMAP_FONT_MAX_GLYPHS ||
            gofs < BITMAP_FONT_DIR_BYTES || gofs > sz ||
            count > (sz - gofs) / 12u) {
            ESP_LOGE(TAG, "bitmap font[%d] count/offset invalid: count=%u gofs=%u",
                     fi, (unsigned)count, (unsigned)gofs);
            free_glyphs(allocated);
            return -5;
        }
        uint32_t rec_end = gofs + count * 12u;
        if (rec_end > sz || bofs < rec_end || bofs > sz) {
            ESP_LOGE(TAG, "bitmap font[%d] table bounds invalid: rec_end=%u bofs=%u sz=%u",
                     fi, (unsigned)rec_end, (unsigned)bofs, (unsigned)sz);
            free_glyphs(allocated);
            return -5;
        }
        ui_glyph_t *g = heap_caps_calloc(count, sizeof(ui_glyph_t),
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!g) {
            ESP_LOGE(TAG, "bitmap font[%d] PSRAM alloc failed: count=%u",
                     fi, (unsigned)count);
            free_glyphs(allocated);
            return -3;
        }
        allocated[fi] = g;
        uint32_t cursor = bofs;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t *r = blob + gofs + i * 12;
            uint8_t w = r[4], h = r[5];
            uint8_t adv = r[8];
            if (w > 64 || h > 64 || adv > 128) {
                ESP_LOGE(TAG, "bitmap font[%d] glyph %u dims invalid: %ux%u adv=%u",
                         fi, (unsigned)i, (unsigned)w, (unsigned)h, (unsigned)adv);
                free_glyphs(allocated);
                return -5;
            }
            g[i].cp = rd32(r);
            g[i].w = w;
            g[i].h = h;
            g[i].xoff = (int8_t)r[6];
            g[i].yoff = (int8_t)r[7];
            g[i].advance = adv;
            size_t bytes = w && h ? (size_t)((w + 1) / 2) * h : 0;
            if (bytes) {
                if (bytes > (size_t)(sz - cursor)) {
                    ESP_LOGE(TAG, "bitmap font[%d] glyph %u bitmap overflow", fi, (unsigned)i);
                    free_glyphs(allocated);
                    return -5;
                }
                g[i].bitmap = blob + cursor;
                cursor += (uint32_t)bytes;
            }
        }
        tmp[fi].size = fsize;
        tmp[fi].line_h = lh;
        tmp[fi].count = (uint16_t)count;
        tmp[fi].glyphs = g;
    }

    ui_font_18_black = tmp[0];
    ui_font_10_medium = tmp[1];
    ui_font_8_medium = tmp[2];
    return 0;
}

int ui_bitmap_font_load(void)
{
    if (s_load_done) {
        return s_ready ? 0 : (s_fallback_active ? -6 : -7);
    }
    s_load_done = true;

    int lfs_err = -1;
    if (!asset_store_is_mounted()) {
        ESP_LOGW(TAG, "LittleFS not mounted, skip bitmap_font.bin load");
        lfs_err = -1;
    } else {
        int64_t t0 = esp_timer_get_time();
        uint8_t *blob = NULL;
        size_t sz = 0;
        esp_err_t err = asset_io_load_file(TAG, asset_store_bitmap_font_path(),
                                           BITMAP_FONT_MIN_BYTES, BITMAP_FONT_MAX_BYTES,
                                           BITMAP_FONT_IO_TIMEOUT_MS, &blob, &sz);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "bitmap_font.bin preload failed: %s", esp_err_to_name(err));
            lfs_err = err == ESP_ERR_NOT_FOUND ? -1 :
                      (err == ESP_ERR_INVALID_SIZE ? -2 :
                       (err == ESP_ERR_NO_MEM ? -3 : -1));
        } else {
            int pr = parse_bitmap_blob(blob, sz);
            if (pr == 0) {
                s_blob = blob;
                s_blob_owned = true;
                s_ready = true;
                s_fallback_active = false;
                ESP_LOGI(TAG, "bitmap fonts loaded from LittleFS: %u B blob in PSRAM (%lld ms)",
                         (unsigned)sz,
                         (long long)((esp_timer_get_time() - t0) / 1000));
                return 0;
            }
            heap_caps_free(blob);
            lfs_err = pr;
        }
    }

    /* 资源缺失/损坏/分配失败：退回编译进固件的 ASCII 小字库，
     * 非 ASCII 字符会落到 '?' 或静态占位，界面可用且不会卡死/复位。 */
    ESP_LOGW(TAG, "bitmap_font.bin unavailable/corrupt (code=%d), using embedded ASCII fallback",
             lfs_err);
    int fr = parse_bitmap_blob(UI_BITMAP_FONT_FALLBACK, UI_BITMAP_FONT_FALLBACK_SIZE);
    if (fr == 0) {
        s_blob = UI_BITMAP_FONT_FALLBACK;
        s_blob_owned = false;
        s_ready = false;
        s_fallback_active = true;
        ESP_LOGW(TAG, "embedded bitmap fallback active: %u B ASCII subset",
                 (unsigned)UI_BITMAP_FONT_FALLBACK_SIZE);
        return lfs_err;
    }
    ESP_LOGE(TAG, "embedded bitmap fallback parse failed (code=%d), using static placeholder",
             fr);
    s_blob = NULL;
    s_blob_owned = false;
    s_ready = false;
    s_fallback_active = false;
    return -7;
}

bool ui_bitmap_font_ready(void)
{
    return s_ready;
}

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

static int missing_advance(const ui_font_t *font)
{
    return (font && font->size > 0) ? (int)font->size : 8;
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

/* 连内嵌小字库都无法解析（极端的 PSRAM 耗尽）时的静态占位框。 */
static void draw_placeholder(s3_hd_canvas_t *c, int x, int y, int size,
                             uint8_t cr, uint8_t cg, uint8_t cb, uint8_t alpha)
{
    int w = size > 4 ? size - 2 : 4;
    int h = size > 2 ? size : 4;
    uint8_t a = (uint8_t)(alpha / 2);
    if (!a) return;
    for (int i = 0; i < w; i++) {
        s3_hd_blend_px(c, x + i, y + 1, cr, cg, cb, a);
        s3_hd_blend_px(c, x + i, y + h, cr, cg, cb, a);
    }
    for (int j = 1; j <= h; j++) {
        s3_hd_blend_px(c, x, y + j, cr, cg, cb, a);
        s3_hd_blend_px(c, x + w - 1, y + j, cr, cg, cb, a);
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
        width += g ? g->advance : (font->glyphs ? (font->size / 2) : missing_advance(font));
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
        if (font->glyphs == NULL) {
            draw_placeholder(c, cursor_x, y, (int)font->size, cr, cg, cb, alpha);
            cursor_x += missing_advance(font) + tracking;
            continue;
        }
        const ui_glyph_t *g = font_glyph(font, cp);
        if (g) {
            draw_glyph(c, g, cursor_x + g->xoff, y + g->yoff, cr, cg, cb, alpha);
            cursor_x += g->advance + tracking;
        } else {
            cursor_x += font->size / 2 + tracking;
        }
    }
    (void)s_blob;
    (void)s_blob_owned;
}

void ui_font_draw_text_center(s3_hd_canvas_t *c, const ui_font_t *font, const char *text,
                              int cx, int y, uint16_t color, uint8_t alpha, int tracking)
{
    int width = ui_font_text_width(font, text, tracking);
    ui_font_draw_text(c, font, text, cx - width / 2, y, color, alpha, tracking);
}
