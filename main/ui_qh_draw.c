#include "ui_qh_draw.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ------------------------------- 颜色/像素 ------------------------------- */

static uint8_t col_r(uint16_t c) { return (uint8_t)(((c >> 11) & 0x1F) * 255 / 31); }
static uint8_t col_g(uint16_t c) { return (uint8_t)(((c >> 5) & 0x3F) * 255 / 63); }
static uint8_t col_b(uint16_t c) { return (uint8_t)((c & 0x1F) * 255 / 31); }

static void blend_color(s3_hd_canvas_t *c, int x, int y, uint16_t color, uint8_t alpha)
{
    if (alpha == 0) return;
    s3_hd_blend_px(c, x, y, col_r(color), col_g(color), col_b(color), alpha);
}

static void blend_rgb(s3_hd_canvas_t *c, int x, int y, int r, int g, int b, uint8_t alpha)
{
    if (alpha == 0) return;
    s3_hd_blend_px(c, x, y, (uint8_t)r, (uint8_t)g, (uint8_t)b, alpha);
}

static int iabs_i(int v) { return v < 0 ? -v : v; }

/* ------------------------------- 基础图元 ------------------------------- */

void qh_line(s3_hd_canvas_t *c, int x0, int y0, int x1, int y1,
             uint16_t color, uint8_t alpha)
{
    int dx = iabs_i(x1 - x0);
    int sx = x0 < x1 ? 1 : -1;
    int dy = -iabs_i(y1 - y0);
    int sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        blend_color(c, x0, y0, color, alpha);
        if (x0 == x1 && y0 == y1) break;
        int e2 = err * 2;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void qh_arc(s3_hd_canvas_t *c, int cx, int cy, int r, int start_deg, int end_deg,
            uint16_t color, uint8_t alpha)
{
    if (r <= 0) return;
    if (end_deg < start_deg) {
        int t = start_deg;
        start_deg = end_deg;
        end_deg = t;
    }
    for (int deg = start_deg; deg <= end_deg; deg++) {
        float rad = (float)deg * (float)M_PI / 180.0f;
        int x = cx + (int)lrintf(cosf(rad) * (float)r);
        int y = cy + (int)lrintf(sinf(rad) * (float)r);
        blend_color(c, x, y, color, alpha);
    }
}

void qh_circle_outline(s3_hd_canvas_t *c, int cx, int cy, int r,
                       uint16_t color, uint8_t alpha)
{
    qh_arc(c, cx, cy, r, 0, 360, color, alpha);
}

void qh_stroke_round(s3_hd_canvas_t *c, int x, int y, int w, int h, int r,
                     uint16_t color, uint8_t alpha)
{
    if (!alpha || w <= 1 || h <= 1) return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r <= 0) {
        qh_line(c, x, y, x + w - 1, y, color, alpha);
        qh_line(c, x, y + h - 1, x + w - 1, y + h - 1, color, alpha);
        qh_line(c, x, y, x, y + h - 1, color, alpha);
        qh_line(c, x + w - 1, y, x + w - 1, y + h - 1, color, alpha);
        return;
    }
    qh_line(c, x + r, y, x + w - r - 1, y, color, alpha);
    qh_line(c, x + r, y + h - 1, x + w - r - 1, y + h - 1, color, alpha);
    qh_line(c, x, y + r, x, y + h - r - 1, color, alpha);
    qh_line(c, x + w - 1, y + r, x + w - 1, y + h - r - 1, color, alpha);
    const int centers[4][2] = {
        {x + r, y + r},
        {x + w - r - 1, y + r},
        {x + r, y + h - r - 1},
        {x + w - r - 1, y + h - r - 1},
    };
    for (int deg = 0; deg <= 90; deg++) {
        float rad = (float)deg * (float)M_PI / 180.0f;
        float co = cosf(rad) * (float)(r - 1);
        float si = sinf(rad) * (float)(r - 1);
        blend_color(c, centers[0][0] - (int)co, centers[0][1] - (int)si, color, alpha);
        blend_color(c, centers[1][0] + (int)co, centers[1][1] - (int)si, color, alpha);
        blend_color(c, centers[2][0] - (int)co, centers[2][1] + (int)si, color, alpha);
        blend_color(c, centers[3][0] + (int)co, centers[3][1] + (int)si, color, alpha);
    }
}

void qh_dot(s3_hd_canvas_t *c, int cx, int cy, int d, uint16_t color, uint8_t alpha)
{
    if (d <= 0) return;
    if (alpha >= 250) {
        s3_hd_fill_ellipse(c, cx, cy, d / 2, d / 2, color);
    } else {
        s3_hd_blend_ellipse(c, cx, cy, d / 2, d / 2, col_r(color), col_g(color), col_b(color), alpha);
    }
}

void qh_fill_bg(s3_hd_canvas_t *c)
{
    s3_hd_fill_rect(c, 0, 0, S3_HD_WIDTH, S3_HD_HEIGHT, QH_BG);
}

/* ------------------------------- 瓷卡/纹样 ------------------------------- */

void qh_card(s3_hd_canvas_t *c, int x, int y, int w, int h, int r,
             bool corners, bool inner_line)
{
    s3_hd_blend_round_rect(c, x - 1, y + 2, w + 2, h + 2, r + 1, 22, 56, 110, 10);
    s3_hd_blend_round_rect(c, x, y + 4, w, h, r, 22, 56, 110, 7);
    s3_hd_fill_round_rect(c, x, y, w, h, r, QH_WARM_WHITE);
    qh_stroke_round(c, x, y, w, h, r, QH_BLUE, 102);
    if (inner_line) {
        qh_stroke_round(c, x + 3, y + 3, w - 6, h - 6, r > 4 ? r - 3 : 1, QH_BLUE, 30);
    }
    if (corners) {
        qh_corner(c, x + 3, y + 3, 12, 0, 112);
        qh_corner(c, x + w - 3 - 12, y + 3, 12, 1, 112);
        qh_corner(c, x + w - 3 - 12, y + h - 3 - 12, 12, 2, 112);
        qh_corner(c, x + 3, y + h - 3 - 12, 12, 3, 112);
    }
}

/* 四角莲纹：外弧 + 内弧 + 卷草钩 + 圆点；四角通过镜像复用同一组坐标。 */
void qh_corner(s3_hd_canvas_t *c, int x, int y, int size, int which, uint8_t alpha)
{
    if (size <= 6) return;
    float s = (float)size / 12.0f;
    int flipx = (which == 1 || which == 2) ? -1 : 1;
    int flipy = (which >= 2) ? -1 : 1;
    int ox = (which == 1 || which == 2) ? size - 1 : 0;
    int oy = (which >= 2) ? size - 1 : 0;

    /* 局部坐标 (lx,ly) → 屏幕，按角镜像。 */
    #define CPX(lx) (x + ox + (flipx) * (int)lrintf((lx) * s))
    #define CPY(ly) (y + oy + (flipy) * (int)lrintf((ly) * s))

    /* 外圈：从下沿到左沿的 1/4 圆角 + 两条直线。 */
    for (int deg = 180; deg <= 270; deg++) {
        float rad = (float)deg * (float)M_PI / 180.0f;
        float lx = 4.5f + cosf(rad) * 4.5f;
        float ly = 5.5f + sinf(rad) * 4.5f;
        blend_rgb(c, CPX(lx), CPY(ly), QH_BLUE_R, QH_BLUE_G, QH_BLUE_B, alpha);
    }
    for (int i = 0; i <= 5; i++) {
        blend_rgb(c, CPX(0), CPY(5.5f + i), QH_BLUE_R, QH_BLUE_G, QH_BLUE_B, alpha);
        blend_rgb(c, CPX(4.5f + i), CPY(1.0f), QH_BLUE_R, QH_BLUE_G, QH_BLUE_B, alpha);
    }
    /* 内圈：缩进 3px 的第二道云头。 */
    for (int deg = 180; deg <= 270; deg++) {
        float rad = (float)deg * (float)M_PI / 180.0f;
        float lx = 6.0f + cosf(rad) * 2.6f;
        float ly = 6.0f + sinf(rad) * 2.6f;
        blend_rgb(c, CPX(lx), CPY(ly), QH_BLUE_R, QH_BLUE_G, QH_BLUE_B, (uint8_t)(alpha * 3 / 5));
    }
    qh_line(c, CPX(3.0f), CPY(11.0f), CPX(3.0f), CPY(8.6f),
            QH_BLUE, (uint8_t)(alpha * 3 / 5));
    qh_line(c, CPX(3.0f), CPY(8.6f), CPX(4.8f), CPY(8.6f),
            QH_BLUE, (uint8_t)(alpha * 3 / 5));
    /* 卷草钩：从左下向内的短曲线。 */
    qh_line(c, CPX(0.2f), CPY(9.5f), CPX(1.8f), CPY(9.5f),
            QH_BLUE, (uint8_t)(alpha * 4 / 5));
    qh_line(c, CPX(1.8f), CPY(9.5f), CPX(1.8f), CPY(7.8f),
            QH_BLUE, (uint8_t)(alpha * 4 / 5));
    qh_dot(c, CPX(4.2f), CPY(4.2f), 2, QH_BLUE, alpha);

    #undef CPX
    #undef CPY
}

void qh_cloud_divider(s3_hd_canvas_t *c, int x, int y, int w, uint8_t alpha)
{
    if (w < 32 || alpha == 0) return;
    int cx = x + w / 2;
    int cy = y + 3;
    int inner = 14;
    int left = cx - inner;
    int right = cx + inner;
    /* 两侧细线分三段渐隐，避免额外渐变缓冲。 */
    for (int seg = 0; seg < 3; seg++) {
        int x0 = x + (left - x) * seg / 3;
        int x1 = x + (left - x) * (seg + 1) / 3;
        uint8_t a = (uint8_t)(alpha * (25 + seg * 28) / 100);
        s3_hd_blend_rect(c, x0, cy, x1 - x0, 1, QH_BLUE_R, QH_BLUE_G, QH_BLUE_B, a);
        x0 = right + (x + w - right) * seg / 3;
        x1 = right + (x + w - right) * (seg + 1) / 3;
        a = (uint8_t)(alpha * (81 - seg * 28) / 100);
        s3_hd_blend_rect(c, x0, cy, x1 - x0, 1, QH_BLUE_R, QH_BLUE_G, QH_BLUE_B, a);
    }
    /* 如意云头：三段云瓣 + 两侧小卷 + 平云脚。 */
    qh_arc(c, cx - 6, cy + 1, 3, 180, 360, QH_BLUE, alpha);
    qh_arc(c, cx, cy, 4, 190, 350, QH_BLUE, alpha);
    qh_arc(c, cx + 6, cy + 1, 3, 180, 360, QH_BLUE, alpha);
    qh_line(c, cx - 8, cy + 3, cx + 8, cy + 3, QH_BLUE, (uint8_t)(alpha * 4 / 5));
    qh_arc(c, cx - 11, cy, 2, 200, 520, QH_BLUE, (uint8_t)(alpha * 4 / 5));
    qh_arc(c, cx + 11, cy, 2, 20, 340, QH_BLUE, (uint8_t)(alpha * 4 / 5));
    qh_line(c, cx - 14, cy, cx - 11, cy, QH_BLUE, (uint8_t)(alpha * 4 / 5));
    qh_line(c, cx + 11, cy, cx + 14, cy, QH_BLUE, (uint8_t)(alpha * 4 / 5));
}

void qh_meander_band(s3_hd_canvas_t *c, int x, int y, int w, int h, uint8_t alpha)
{
    if (w <= 12 || h <= 2 || alpha == 0) return;
    /* 12×8 回纹的 5px 压缩版；每个循环共用一条底边。 */
    for (int px = 0; px < w; px += 12) {
        int bx = x + px;
        int bw = (px + 12 <= w) ? 12 : (w - px);
        if (bw < 4) break;
        qh_line(c, bx, y + h - 1, bx + bw, y + h - 1, QH_BLUE, alpha);
        qh_line(c, bx, y + h - 1, bx, y, QH_BLUE, alpha);
        int top = bw > 8 ? 8 : bw - 2;
        qh_line(c, bx, y, bx + top, y, QH_BLUE, alpha);
        qh_line(c, bx + top, y, bx + top, y + h - 2, QH_BLUE, alpha);
        qh_line(c, bx + top, y + h - 2, bx + top / 2, y + h - 2, QH_BLUE, alpha);
        qh_line(c, bx + top / 2, y + h - 2, bx + top / 2, y + 2, QH_BLUE, alpha);
        qh_line(c, bx + top / 2, y + 2, bx + top - 1, y + 2, QH_BLUE, alpha);
    }
}

/* ------------------------------- 文字 ------------------------------- */

/* 返回 s 开头一个合法 UTF-8 序列的字节数。
 * remaining 为含 lead byte 的剩余字节数；截断或 continuation 非法时
 * 返回 1，让调用方按单字节跳过，绝不越过字符串末尾。 */
static int utf8_seq_len(const char *s, size_t remaining)
{
    const unsigned char *p = (const unsigned char *)s;
    unsigned char c = p[0];
    int need;
    if (c < 0x80) return 1;
    if (c >= 0xC2 && c <= 0xDF) need = 2;        /* C0/C1 属 overlong，按非法处理 */
    else if (c >= 0xE0 && c <= 0xEF) need = 3;
    else if (c >= 0xF0 && c <= 0xF4) need = 4;    /* F5..FF 属非法 lead */
    else return 1;
    if (remaining < (size_t)need) return 1;      /* 结尾截断：只吞 lead byte */
    for (int i = 1; i < need; i++) {
        if ((p[i] & 0xC0) != 0x80) return 1;     /* 非法 continuation */
    }
    return need;
}

void qh_text(s3_hd_canvas_t *c, const ui_font_t *font, const char *text,
             int x, int y, uint16_t color, uint8_t alpha, int tracking)
{
    if (font == NULL || text == NULL) return;
    ui_font_draw_text(c, font, text, x, y, color, alpha, tracking);
}

void qh_text_center(s3_hd_canvas_t *c, const ui_font_t *font, const char *text,
                    int cx, int y, uint16_t color, uint8_t alpha, int tracking)
{
    if (font == NULL || text == NULL) return;
    ui_font_draw_text_center(c, font, text, cx, y, color, alpha, tracking);
}

void qh_text_right(s3_hd_canvas_t *c, const ui_font_t *font, const char *text,
                   int right, int y, uint16_t color, uint8_t alpha, int tracking)
{
    if (font == NULL || text == NULL) return;
    int w = ui_font_text_width(font, text, tracking);
    ui_font_draw_text(c, font, text, right - w, y, color, alpha, tracking);
}

void qh_text_ellipsis(s3_hd_canvas_t *c, const ui_font_t *font, const char *text,
                      int x, int y, int max_w, uint16_t color, uint8_t alpha,
                      int tracking)
{
    if (font == NULL || text == NULL) return;
    int full = ui_font_text_width(font, text, tracking);
    if (max_w <= 0 || full <= max_w) {
        ui_font_draw_text(c, font, text, x, y, color, alpha, tracking);
        return;
    }
    const char *cursor = text;
    const char *end = text + strlen(text);
    const char *last = text;
    int width = 0;
    int ell_w = ui_font_text_width(font, "…", tracking);
    while (cursor < end) {
        int len = utf8_seq_len(cursor, (size_t)(end - cursor));
        const char *next = cursor + len;
        int char_w = ui_font_text_width(font, cursor, tracking) -
                     ui_font_text_width(font, next, tracking);
        if (width + char_w + ell_w > max_w) break;
        width += char_w;
        last = next;
        cursor = next;
    }
    char buf[128];
    size_t n = (size_t)(last - text);
    if (n > sizeof(buf) - 4) n = sizeof(buf) - 4;
    /* 缓冲上限也不能把一个多字节字符切成半个，否则绘图端会继续越界解码。 */
    while (n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80) n--;
    memcpy(buf, text, n);
    memcpy(buf + n, "…", 3);
    buf[n + 3] = '\0';
    ui_font_draw_text(c, font, buf, x, y, color, alpha, tracking);
}

static qh_dynamic_text_cb_t s_dyn_text_cb;

void qh_set_dynamic_text_cb(qh_dynamic_text_cb_t cb)
{
    s_dyn_text_cb = cb;
}

bool qh_text_dynamic(s3_hd_canvas_t *c, const char *text, int x, int y,
                     int max_w, uint16_t color, uint8_t alpha, int px)
{
    if (text == NULL) return false;
    if (s_dyn_text_cb && s_dyn_text_cb(c, text, x, y, max_w, color, alpha, px)) {
        return true;
    }
    const ui_font_t *font = (px >= 16) ? &ui_font_18_black : &ui_font_10_medium;
    qh_text_ellipsis(c, font, text, x, y, max_w, color, alpha, 0);
    return true;
}

/* ------------------------------- 开关/滑条 ------------------------------- */

void qh_switch(s3_hd_canvas_t *c, int x, int y, bool on, uint8_t alpha)
{
    if (alpha == 0) return;
    if (on) {
        s3_hd_blend_round_rect(c, x, y, 36, 20, 10, QH_BLUE_R, QH_BLUE_G, QH_BLUE_B, alpha);
        s3_hd_blend_round_rect(c, x + 1, y + 1, 34, 18, 9, 22, 56, 110, (uint8_t)(alpha / 3));
    } else {
        s3_hd_blend_round_rect(c, x, y, 36, 20, 10, 229, 234, 241, alpha);
        qh_stroke_round(c, x, y, 36, 20, 10, QH_BLUE, (uint8_t)(alpha * 26 / 255));
    }
    int kx = x + (on ? 26 : 10);
    int ky = y + 10;
    s3_hd_blend_ellipse(c, kx, ky + 1, 8, 8, 22, 56, 110, (uint8_t)(alpha * 30 / 255));
    s3_hd_blend_ellipse(c, kx, ky, 8, 8, 255, 255, 255, alpha);
    s3_hd_blend_ellipse(c, kx, ky, 7, 7, 255, 255, 255, alpha);
}

void qh_slider(s3_hd_canvas_t *c, int x, int y, int w, int value,
               bool auto_fill, bool dragging)
{
    if (w < 24) return;
    if (value < 0) value = 0;
    if (value > 100) value = 100;
    int tx = x + 10;
    int tw = w - 20;
    int ty = y + 18;
    int thumb_x = tx + (tw * value + 50) / 100;

    s3_hd_fill_round_rect(c, tx, ty, tw, 4, 2, QH_TRACK);
    int fill = tw * value / 100;
    if (fill > 0) {
        if (auto_fill) {
            s3_hd_fill_round_rect(c, tx, ty, fill, 4, 2, QH_BLUE_MID);
        } else {
            s3_hd_fill_round_rect(c, tx, ty, fill, 4, 2, QH_BLUE_DEEP);
            s3_hd_fill_round_rect(c, tx + fill / 2, ty, fill - fill / 2, 4, 2, QH_BLUE);
        }
    }
    if (dragging) {
        s3_hd_blend_ellipse(c, thumb_x, y + 20, 14, 14, QH_BLUE_R, QH_BLUE_G, QH_BLUE_B, 30);
    }
    uint16_t ring = auto_fill ? QH_BLUE_MID : QH_BLUE;
    s3_hd_fill_ellipse(c, thumb_x, y + 20, 10, 10, ring);
    s3_hd_fill_ellipse(c, thumb_x, y + 20, 8, 8, QH_WHITE);
    s3_hd_fill_ellipse(c, thumb_x, y + 20, 2, 2, ring);
}

int qh_slider_value(int x, int w, int px)
{
    int tw = w - 20;
    if (tw <= 0) return 0;
    int v = (px - (x + 10)) * 100 / tw;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    return v;
}

/* ------------------------------- 图标 ------------------------------- */

static void fill_triangle_right(s3_hd_canvas_t *c, int x, int y, int w, int h,
                                uint16_t color, uint8_t alpha)
{
    int half = h / 2;
    for (int row = 0; row < h; row++) {
        int dist = row > half ? row - half : half - row;
        int ww = w - (dist * 2 * w) / (h > 1 ? h : 1);
        if (ww < 1) ww = 1;
        s3_hd_blend_rect(c, x, y + row, ww, 1,
                         col_r(color), col_g(color), col_b(color), alpha);
    }
}

static void fill_triangle_left(s3_hd_canvas_t *c, int x, int y, int w, int h,
                               uint16_t color, uint8_t alpha)
{
    int half = h / 2;
    for (int row = 0; row < h; row++) {
        int dist = row > half ? row - half : half - row;
        int ww = w - (dist * 2 * w) / (h > 1 ? h : 1);
        if (ww < 1) ww = 1;
        s3_hd_blend_rect(c, x + w - ww, y + row, ww, 1,
                         col_r(color), col_g(color), col_b(color), alpha);
    }
}

void qh_icon_sun(s3_hd_canvas_t *c, int x, int y, int size, uint16_t color, uint8_t alpha)
{
    int cx = x + size / 2;
    int cy = y + size / 2;
    qh_circle_outline(c, cx, cy, size * 22 / 100, color, alpha);
    for (int i = 0; i < 8; i++) {
        float a = (float)i * (float)M_PI / 4.0f;
        int r0 = size * 34 / 100;
        int r1 = size * 46 / 100;
        qh_line(c, cx + (int)lrintf(cosf(a) * r0), cy + (int)lrintf(sinf(a) * r0),
                cx + (int)lrintf(cosf(a) * r1), cy + (int)lrintf(sinf(a) * r1),
                color, alpha);
    }
}

void qh_icon_speaker(s3_hd_canvas_t *c, int x, int y, int size, uint16_t color, uint8_t alpha)
{
    int h = size;
    int bx = x + size * 14 / 100;
    int bw = size * 24 / 100;
    int by = y + h * 36 / 100;
    int bh = h * 30 / 100;
    s3_hd_blend_rect(c, bx, by, bw, bh, col_r(color), col_g(color), col_b(color), alpha);
    int tipx = x + size * 60 / 100;
    int top = y + h * 17 / 100;
    int bot = y + h * 83 / 100;
    qh_line(c, bx + bw, by, tipx, top, color, alpha);
    qh_line(c, bx + bw, by + bh, tipx, bot, color, alpha);
    qh_line(c, tipx, top, tipx, bot, color, alpha);
    qh_arc(c, x + size * 58 / 100, y + h / 2, size * 30 / 100, 315, 405, color, alpha);
    qh_arc(c, x + size * 58 / 100, y + h / 2, size * 43 / 100, 320, 400, color, (uint8_t)(alpha * 3 / 5));
}

void qh_icon_plate(s3_hd_canvas_t *c, int x, int y, int size, uint16_t color, uint8_t alpha)
{
    int cx = x + size / 2;
    int cy = y + size / 2;
    qh_circle_outline(c, cx, cy, size * 42 / 100, color, alpha);
    qh_circle_outline(c, cx, cy, size * 25 / 100, color, (uint8_t)(alpha * 7 / 10));
    qh_dot(c, cx, cy, size * 9 / 100 + 1, color, alpha);
    for (int i = 0; i < 4; i++) {
        float a = (float)i * (float)M_PI / 2.0f;
        int r0 = size * 45 / 100;
        int r1 = size * 49 / 100;
        qh_line(c, cx + (int)lrintf(cosf(a) * r0), cy + (int)lrintf(sinf(a) * r0),
                cx + (int)lrintf(cosf(a) * r1), cy + (int)lrintf(sinf(a) * r1),
                color, (uint8_t)(alpha * 6 / 10));
    }
}

void qh_icon_tune(s3_hd_canvas_t *c, int x, int y, int size, uint16_t color, uint8_t alpha)
{
    int lx = x + size * 8 / 100;
    int rx = x + size * 92 / 100;
    int ys[3] = {y + size * 26 / 100, y + size * 50 / 100, y + size * 74 / 100};
    int kx[3] = {x + size * 36 / 100, x + size * 64 / 100, x + size * 30 / 100};
    int kr = size * 11 / 100;
    for (int i = 0; i < 3; i++) {
        qh_line(c, lx, ys[i], rx, ys[i], color, (uint8_t)(alpha * 55 / 100));
        s3_hd_fill_ellipse(c, kx[i], ys[i], kr, kr, QH_WHITE);
        qh_circle_outline(c, kx[i], ys[i], kr, color, alpha);
    }
}

void qh_icon_lamp(s3_hd_canvas_t *c, int x, int y, int size, uint16_t color, uint8_t alpha)
{
    int cx = x + size / 2;
    int cy = y + size * 42 / 100;
    int r = size * 26 / 100;
    qh_arc(c, cx, cy, r, 200, 340, color, alpha);
    qh_line(c, cx - r, cy, cx - r, cy + size * 10 / 100, color, alpha);
    qh_line(c, cx + r, cy, cx + r, cy + size * 10 / 100, color, alpha);
    qh_line(c, cx - size * 16 / 100, y + size * 58 / 100,
            cx + size * 16 / 100, y + size * 58 / 100, color, alpha);
    qh_line(c, cx - size * 12 / 100, y + size * 78 / 100,
            cx + size * 12 / 100, y + size * 78 / 100, color, alpha);
}

static void icon_scale(s3_hd_canvas_t *c, int x, int y, int s,
                       uint16_t color, uint8_t alpha)
{
    qh_stroke_round(c, x + s * 12 / 100, y + s * 12 / 100, s * 76 / 100, s * 76 / 100,
                    s * 20 / 100, color, alpha);
    qh_arc(c, x + s / 2, y + s * 62 / 100, s * 20 / 100, 200, 340, color, alpha);
    qh_line(c, x + s / 2, y + s * 28 / 100, x + s / 2, y + s * 40 / 100, color, alpha);
}

static void icon_charger(s3_hd_canvas_t *c, int x, int y, int s,
                         uint16_t color, uint8_t alpha)
{
    qh_stroke_round(c, x + s * 28 / 100, y + s * 12 / 100, s * 44 / 100, s * 78 / 100,
                    s * 12 / 100, color, alpha);
    qh_line(c, x + s * 40 / 100, y + s * 12 / 100, x + s * 40 / 100, y + s * 28 / 100, color, alpha);
    qh_line(c, x + s * 60 / 100, y + s * 12 / 100, x + s * 60 / 100, y + s * 28 / 100, color, alpha);
    qh_line(c, x + s * 42 / 100, y + s * 68 / 100, x + s * 58 / 100, y + s * 68 / 100, color, alpha);
}

static void icon_snow(s3_hd_canvas_t *c, int x, int y, int s,
                      uint16_t color, uint8_t alpha)
{
    int cx = x + s / 2;
    int cy = y + s / 2;
    int r = s * 34 / 100;
    qh_line(c, cx - r, cy, cx + r, cy, color, alpha);
    qh_line(c, cx - r / 2, cy - r * 86 / 100, cx + r / 2, cy + r * 86 / 100, color, alpha);
    qh_line(c, cx - r / 2, cy + r * 86 / 100, cx + r / 2, cy - r * 86 / 100, color, alpha);
}

static void icon_curtain(s3_hd_canvas_t *c, int x, int y, int s,
                         uint16_t color, uint8_t alpha)
{
    qh_line(c, x + s * 14 / 100, y + s * 16 / 100, x + s * 86 / 100, y + s * 16 / 100, color, alpha);
    qh_stroke_round(c, x + s * 22 / 100, y + s * 28 / 100, s * 22 / 100, s * 54 / 100,
                    s * 11 / 100, color, alpha);
    qh_stroke_round(c, x + s * 56 / 100, y + s * 28 / 100, s * 22 / 100, s * 54 / 100,
                    s * 11 / 100, color, alpha);
}

static void icon_outlet(s3_hd_canvas_t *c, int x, int y, int s,
                        uint16_t color, uint8_t alpha)
{
    qh_stroke_round(c, x + s * 16 / 100, y + s * 10 / 100, s * 68 / 100, s * 80 / 100,
                    s * 18 / 100, color, alpha);
    qh_line(c, x + s * 38 / 100, y + s * 32 / 100, x + s * 38 / 100, y + s * 48 / 100, color, alpha);
    qh_line(c, x + s * 62 / 100, y + s * 32 / 100, x + s * 62 / 100, y + s * 48 / 100, color, alpha);
    qh_line(c, x + s * 44 / 100, y + s * 68 / 100, x + s * 56 / 100, y + s * 68 / 100, color, alpha);
}

static void icon_generic(s3_hd_canvas_t *c, int x, int y, int s,
                         uint16_t color, uint8_t alpha)
{
    qh_stroke_round(c, x + s * 18 / 100, y + s * 18 / 100, s * 64 / 100, s * 64 / 100,
                    s * 16 / 100, color, alpha);
    qh_line(c, x + s * 50 / 100, y + s * 38 / 100, x + s * 50 / 100, y + s * 62 / 100,
            color, alpha);
}

void qh_icon_device(s3_hd_canvas_t *c, int x, int y, int size, const char *type,
                    uint16_t color, uint8_t alpha)
{
    if (type && (strstr(type, "light") || strstr(type, "bulb"))) {
        qh_icon_lamp(c, x, y, size, color, alpha);
    } else if (type && strstr(type, "scale")) {
        icon_scale(c, x, y, size, color, alpha);
    } else if (type && (strstr(type, "charger") || strstr(type, "plug"))) {
        icon_charger(c, x, y, size, color, alpha);
    } else if (type && (strstr(type, "ac") || strstr(type, "air") ||
                        strstr(type, "conditioner"))) {
        icon_snow(c, x, y, size, color, alpha);
    } else if (type && strstr(type, "curtain")) {
        icon_curtain(c, x, y, size, color, alpha);
    } else if (type && (strstr(type, "outlet") || strstr(type, "socket"))) {
        icon_outlet(c, x, y, size, color, alpha);
    } else {
        icon_generic(c, x, y, size, color, alpha);
    }
}

void qh_icon_chevron(s3_hd_canvas_t *c, int x, int y, int size, bool left,
                     uint16_t color, uint8_t alpha)
{
    int mid = y + size / 2;
    int x0 = left ? x + size * 3 / 4 : x + size / 4;
    int x1 = left ? x + size / 4 : x + size * 3 / 4;
    qh_line(c, x0, y + size / 6, x1, mid, color, alpha);
    qh_line(c, x1, mid, x0, y + size - size / 6, color, alpha);
}

void qh_icon_transport(s3_hd_canvas_t *c, int cx, int cy, int kind, bool playing,
                       uint16_t color, uint8_t alpha)
{
    if (kind == 1) {
        if (playing) {
            s3_hd_blend_rect(c, cx - 5, cy - 7, 3, 14, col_r(color), col_g(color), col_b(color), alpha);
            s3_hd_blend_rect(c, cx + 2, cy - 7, 3, 14, col_r(color), col_g(color), col_b(color), alpha);
        } else {
            fill_triangle_right(c, cx - 7, cy - 8, 16, 16, color, alpha);
        }
        return;
    }
    if (kind == 0) {
        s3_hd_blend_rect(c, cx - 10, cy - 7, 2, 14, col_r(color), col_g(color), col_b(color), alpha);
        fill_triangle_left(c, cx - 6, cy - 8, 16, 16, color, alpha);
    } else {
        fill_triangle_right(c, cx - 8, cy - 8, 16, 16, color, alpha);
        s3_hd_blend_rect(c, cx + 9, cy - 7, 2, 14, col_r(color), col_g(color), col_b(color), alpha);
    }
}

void qh_icon_box(s3_hd_canvas_t *c, int x, int y, int size, int radius, bool dim)
{
    if (dim) {
        s3_hd_fill_round_rect(c, x, y, size, size, radius, QH_OFFLINE_BG);
        qh_stroke_round(c, x, y, size, size, radius, QH_INK3, 56);
    } else {
        s3_hd_fill_round_rect(c, x, y, size, size, radius, QH_ICON_BG);
        s3_hd_blend_rect(c, x + 2, y + 1, size - 4, size / 2, 255, 255, 255, 110);
        qh_stroke_round(c, x, y, size, size, radius, QH_BLUE, 46);
        qh_stroke_round(c, x + 1, y + 1, size - 2, size - 2,
                        radius > 1 ? radius - 1 : 1, QH_WHITE, 100);
    }
}

/* ------------------------------- 莲纹盘 ------------------------------- */

static void lotus_px(s3_hd_canvas_t *c, float x, float y, uint16_t color, uint8_t alpha)
{
    blend_color(c, (int)lrintf(x), (int)lrintf(y), color, alpha);
}

void qh_lotus(s3_hd_canvas_t *c, int cx, int cy, int radius, uint16_t color, uint8_t alpha)
{
    if (radius < 12 || alpha == 0) return;
    /* 外圈四重瓷盘线：两实两虚，靠近中心逐渐变淡。 */
    qh_circle_outline(c, cx, cy, radius, color, (uint8_t)(alpha * 55 / 100));
    qh_circle_outline(c, cx, cy, radius * 86 / 100, color, (uint8_t)(alpha * 90 / 100));
    qh_circle_outline(c, cx, cy, radius * 76 / 100, color, (uint8_t)(alpha * 42 / 100));
    for (int deg = 0; deg < 360; deg += 13) {
        float rad = (float)deg * (float)M_PI / 180.0f;
        lotus_px(c, (float)cx + cosf(rad) * (float)(radius * 96 / 100),
                 (float)cy + sinf(rad) * (float)(radius * 96 / 100),
                 color, (uint8_t)(alpha * 60 / 100));
        lotus_px(c, (float)cx + cosf(rad) * (float)(radius * 62 / 100),
                 (float)cy + sinf(rad) * (float)(radius * 62 / 100),
                 color, (uint8_t)(alpha * 55 / 100));
    }

    /* 八瓣莲：每瓣两条曲线 + 中央叶脉；用 20 段折线近似花瓣轮廓。 */
    for (int p = 0; p < 8; p++) {
        float ang = (float)p * (float)M_PI / 4.0f - (float)M_PI / 2.0f;
        float dx = cosf(ang), dy = sinf(ang);
        float nx = -dy, ny = dx;
        float prev_lx = 0, prev_ly = 0, prev_rx = 0, prev_ry = 0;
        for (int i = 0; i <= 20; i++) {
            float t = (float)i / 20.0f;
            float rr = (float)radius * (0.17f + 0.61f * t);
            float half = (float)radius * 0.13f * sinf((float)M_PI * t);
            float bx = (float)cx + dx * rr;
            float by = (float)cy + dy * rr;
            float lx = bx + nx * half, ly = by + ny * half;
            float rx = bx - nx * half, ry = by - ny * half;
            if (i > 0) {
                qh_line(c, (int)lrintf(prev_lx), (int)lrintf(prev_ly),
                        (int)lrintf(lx), (int)lrintf(ly), color,
                        (uint8_t)(alpha * 88 / 100));
                qh_line(c, (int)lrintf(prev_rx), (int)lrintf(prev_ry),
                        (int)lrintf(rx), (int)lrintf(ry), color,
                        (uint8_t)(alpha * 88 / 100));
            }
            prev_lx = lx; prev_ly = ly; prev_rx = rx; prev_ry = ry;
        }
        qh_line(c, (int)lrintf((float)cx + dx * (float)radius * 0.20f),
                (int)lrintf((float)cy + dy * (float)radius * 0.20f),
                (int)lrintf((float)cx + dx * (float)radius * 0.72f),
                (int)lrintf((float)cy + dy * (float)radius * 0.72f),
                color, (uint8_t)(alpha * 55 / 100));
    }

    /* 中心莲蓬 + 花蕊点。 */
    qh_circle_outline(c, cx, cy, radius * 15 / 100, color, (uint8_t)(alpha * 75 / 100));
    qh_circle_outline(c, cx, cy, radius * 9 / 100, color, (uint8_t)(alpha * 55 / 100));
    qh_dot(c, cx, cy, radius * 4 / 100 + 1, color, alpha);
    for (int i = 0; i < 4; i++) {
        float a = (float)i * (float)M_PI / 2.0f;
        qh_dot(c, cx + (int)lrintf(cosf(a) * (float)radius * 93 / 100),
               cy + (int)lrintf(sinf(a) * (float)radius * 93 / 100),
               2, color, (uint8_t)(alpha * 75 / 100));
    }
}
