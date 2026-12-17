#include "ui_qh_pages.h"

#include <stdio.h>
#include <string.h>

#include "ui_qh_draw.h"

#define HDR_X 8
#define HDR_Y 8
#define HDR_W 304
#define HDR_H 48
#define CONTENT_Y 64
#define PAGE_W 320
#define PAGE_H 240

#define MUSIC_ALBUM_X 8
#define MUSIC_ALBUM_Y 64
#define MUSIC_ALBUM_W 120
#define MUSIC_TRACK_X 136
#define MUSIC_TRACK_Y 64
#define MUSIC_TRACK_W 176
#define MUSIC_TRACK_H 120
#define MUSIC_VOL_X 8
#define MUSIC_VOL_Y 192
#define MUSIC_VOL_W 304
#define MUSIC_VOL_H 40

#define QUICK_BRIGHT_X 8
#define QUICK_BRIGHT_Y 64
#define QUICK_BRIGHT_W 304
#define QUICK_BRIGHT_H 96
#define QUICK_VOL_X 8
#define QUICK_VOL_Y 168
#define QUICK_VOL_W 304
#define QUICK_VOL_H 64
#define QUICK_ROTATE_X 150
#define QUICK_ROTATE_Y 18
#define QUICK_ROTATE_W 80
#define QUICK_ROTATE_H 28
#define QUICK_AUTO_ROTATE_X 232
#define QUICK_AUTO_ROTATE_W 76

#define MIJIA_SUM_Y 64
#define MIJIA_LIST_X 8
#define MIJIA_LIST_Y 88
#define MIJIA_LIST_W 304
#define MIJIA_ROW_H 44

static int sx(int xoff, int x) { return x + xoff; }

/* 动态层按 bbox 跳过裁剪区外的元素：脏区只重绘相交部分，避免小块更新仍
 * 扫完整页（尤其莲纹/文字/按钮的逐像素循环）。 */
static bool clip_hits(const s3_hd_canvas_t *c, int x, int y, int w, int h)
{
    if (!c->clip_on) {
        return true;
    }
    return x < c->clip_x1 && x + w > c->clip_x0 &&
           y < c->clip_y1 && y + h > c->clip_y0;
}

static void fmt_mmss(char *buf, size_t len, int sec)
{
    if (sec < 0) sec = 0;
    int min = sec / 60;
    if (min > 99) min = 99;   /* 目标缓冲 8B，限制到 99:59 避免 -O2 截断告警 */
    snprintf(buf, len, "%02d:%02d", min, sec % 60);
}

static void draw_pill(s3_hd_canvas_t *c, int right, int y, const char *text,
                      uint16_t dot_color)
{
    int tw = ui_font_text_width(&ui_font_8_medium, text, 0);
    int w = tw + 24;
    if (w < 64) w = 64;
    int x = right - w;
    s3_hd_fill_round_rect(c, x, y, w, 22, 11, QH_BLUE_MIST);
    qh_stroke_round(c, x, y, w, 22, 11, QH_BLUE, 61);
    qh_stroke_round(c, x + 1, y + 1, w - 2, 20, 10, QH_WHITE, 190);
    qh_dot(c, x + 9, y + 11, 5, dot_color, 255);
    qh_text(c, &ui_font_8_medium, text, x + 17, y + 4, QH_BLUE_DEEP, 240, 0);
}

/* 题签分两层：静态白瓷卡/返回键/标题/回纹带只画进背景帧缓冲；右侧状态丸
 * 或快捷页旋转控制随状态变化，留给动态层。 */
static void draw_header_bg(s3_hd_canvas_t *c, int xoff,
                           const char *kicker, const char *title)
{
    int hx = sx(xoff, HDR_X);
    qh_card(c, hx, HDR_Y, HDR_W, HDR_H, 20, true, true);

    /* 返回热区 40×40：视觉 30 圆 + 9×12 chevron。 */
    int bx = hx + 8;
    int by = HDR_Y + 10;
    s3_hd_fill_ellipse(c, bx + 20, by + 20, 15, 15, QH_BLUE_WASH);
    qh_circle_outline(c, bx + 20, by + 20, 15, QH_BLUE, 78);
    qh_circle_outline(c, bx + 20, by + 20, 14, QH_WHITE, 170);
    qh_line(c, bx + 23, by + 14, bx + 17, by + 20, QH_BLUE, 235);
    qh_line(c, bx + 17, by + 20, bx + 23, by + 26, QH_BLUE, 235);

    qh_line(c, hx + 52, HDR_Y + 16, hx + 52, HDR_Y + 41, QH_BLUE, 46);

    qh_text(c, &ui_font_8_medium, kicker, hx + 64, HDR_Y + 9, QH_INK3, 235, 1);
    qh_text(c, &ui_font_18_black, title, hx + 63, HDR_Y + 18, QH_BLUE_DEEP, 255, 1);

    qh_meander_band(c, hx + 14, HDR_Y + 40, HDR_W - 28, 5, 48);
}

static void draw_header_fg(s3_hd_canvas_t *c, int xoff, const char *pill,
                           uint16_t dot_color)
{
    int hx = sx(xoff, HDR_X);
    if (!clip_hits(c, hx + HDR_W - 140, HDR_Y + 10, 140, 28)) {
        return;
    }
    draw_pill(c, hx + HDR_W - 11, HDR_Y + 13, pill, dot_color);
}

/* -------------------------------- 音乐页 -------------------------------- */

static void render_music_bg(s3_hd_canvas_t *c, int xoff)
{
    draw_header_bg(c, xoff, "AIRPLAY · 青花乐府", "音乐");

    int ax = sx(xoff, MUSIC_ALBUM_X);
    int ay = MUSIC_ALBUM_Y;

    /* 120×120 瓷盘封面：真实 artwork 尚未接入自绘层，先画设计稿的莲纹盘。 */
    qh_card(c, ax, ay, MUSIC_ALBUM_W, MUSIC_ALBUM_W, 16, false, false);
    int px = ax + 3, py = ay + 3;
    s3_hd_fill_round_rect(c, px, py, 114, 114, 13, QH_WARM_WHITE);
    qh_stroke_round(c, px, py, 114, 114, 13, QH_BLUE, 128);
    qh_stroke_round(c, px + 4, py + 4, 106, 106, 9, QH_BLUE, 66);
    qh_lotus(c, ax + 60, ay + 56, 39, QH_BLUE, 215);

    /* 右上“瓷”印 + 底部盘铭。 */
    s3_hd_fill_round_rect(c, ax + 97, ay + 6, 17, 17, 3, QH_BLUE);
    qh_text_center(c, &ui_font_8_medium, "瓷", ax + 105, ay + 9, QH_WHITE, 245, 0);
    qh_text_center(c, &ui_font_8_medium, "青花 · NOW PLAYING",
                   ax + 60, ay + 100, QH_BLUE, 180, 0);

    int tx = sx(xoff, MUSIC_TRACK_X);
    int ty = MUSIC_TRACK_Y;
    qh_card(c, tx, ty, MUSIC_TRACK_W, MUSIC_TRACK_H, 16, true, true);
    qh_cloud_divider(c, tx + 8, ty + 45, 160, 155);
    s3_hd_fill_round_rect(c, tx + 8, ty + 56, 160, 3, 1, QH_TRACK);

    int vx = sx(xoff, MUSIC_VOL_X);
    int vy = MUSIC_VOL_Y;
    qh_card(c, vx, vy, MUSIC_VOL_W, MUSIC_VOL_H, 16, true, true);
    qh_icon_speaker(c, vx + 12, vy + 13, 14, QH_BLUE, 230);
}

static void render_music_fg(s3_hd_canvas_t *c, const ui_qh_state_t *st, int xoff)
{
    const char *pill = "待连接";
    uint16_t dot = QH_INK4;
    if (st->airplay_active) {
        if (st->playing) {
            pill = "播放中";
            dot = QH_GREEN;
        } else if (st->track[0] == '\0' && st->dur_sec <= 0) {
            pill = "连接中";
            dot = QH_AMBER;
        } else {
            pill = "已暂停";
            dot = QH_INK4;
        }
    }
    draw_header_fg(c, xoff, pill, dot);

    int ax = sx(xoff, MUSIC_ALBUM_X);
    int ay = MUSIC_ALBUM_Y;
    int px = ax + 3, py = ay + 3;
    if (!st->airplay_active && clip_hits(c, px, py, 114, 114)) {
        s3_hd_blend_round_rect(c, px, py, 114, 114, 13, 247, 245, 240, 236);
        qh_text_center(c, &ui_font_8_medium, "AIRPLAY", ax + 60, ay + 49, QH_INK3, 240, 1);
        qh_text_center(c, &ui_font_10_medium, "待连接", ax + 60, ay + 61, QH_BLUE_DEEP, 255, 0);
    }

    int tx = sx(xoff, MUSIC_TRACK_X);
    int ty = MUSIC_TRACK_Y;
    if (clip_hits(c, tx + 8, ty + 6, 160, 18)) {
        const char *title = st->airplay_active
                                ? (st->track[0] ? st->track
                                                : (st->dur_sec > 0 ? "未命名曲目" : "正在连接…"))
                                : "未连接";
        qh_text_dynamic(c, title, tx + 8, ty + 6, 160, QH_INK, 255, 18);
    }
    if (clip_hits(c, tx + 8, ty + 31, 160, 12)) {
        const char *artist = st->airplay_active
                                 ? (st->artist[0] ? st->artist : "AirPlay")
                                 : "在 iPhone 上选择 AirPlay";
        qh_text_dynamic(c, artist, tx + 8, ty + 31, 160, QH_INK2, 255, 10);
    }

    int pos = st->pos_sec;
    if (pos < 0) pos = 0;
    if (st->dur_sec > 0 && pos > st->dur_sec) pos = st->dur_sec;
    if (st->airplay_active && st->dur_sec > 0 && pos > 0 &&
        clip_hits(c, tx + 8, ty + 56, 160, 3)) {
        int fill = 160 * pos / st->dur_sec;
        if (fill > 0) {
            s3_hd_fill_round_rect(c, tx + 8, ty + 56, fill, 3, 1, QH_BLUE);
        }
    }
    if (clip_hits(c, tx + 8, ty + 61, 160, 12)) {
        char cur[8] = "--:--";
        char total[8] = "--:--";
        if (st->airplay_active) {
            fmt_mmss(cur, sizeof(cur), pos);
            if (st->dur_sec > 0) fmt_mmss(total, sizeof(total), st->dur_sec);
        }
        qh_text(c, &ui_font_8_medium, cur, tx + 8, ty + 61, QH_INK2, 245, 0);
        qh_text_right(c, &ui_font_8_medium, total, tx + 168, ty + 61, QH_INK2, 245, 0);
    }

    bool enabled = st->airplay_active;
    int by = ty + 72;
    int bx0 = tx + 20;
    if (clip_hits(c, tx + 16, by, 152, 42)) {
        for (int i = 0; i < 3; i++) {
            int cx = bx0 + 20 + i * 48;
            if (i == 1) {
                uint16_t bg = enabled ? QH_BLUE : QH_TRACK;
                s3_hd_blend_ellipse(c, cx, by + 20, 20, 20, 34, 85, 164, enabled ? 55 : 12);
                s3_hd_fill_ellipse(c, cx, by + 20, 20, 20, bg);
                if (enabled) {
                    s3_hd_blend_ellipse(c, cx - 5, by + 13, 8, 6, 255, 255, 255, 34);
                }
            }
            uint16_t ic = enabled ? (i == 1 ? QH_WHITE : QH_BLUE_DEEP) : QH_INK4;
            uint8_t ia = enabled ? (i == 1 ? 255 : 235) : 92;
            qh_icon_transport(c, cx, by + 20, i, st->playing, ic, ia);
        }
    }

    int vx = sx(xoff, MUSIC_VOL_X);
    int vy = MUSIC_VOL_Y;
    if (clip_hits(c, vx + 8, vy, 296, 40)) {
        qh_slider(c, vx + 36, vy, 224, st->volume, false,
                  st->dragging == 2);
        char vol[8];
        snprintf(vol, sizeof(vol), "%d%%", st->volume);
        qh_text_right(c, &ui_font_8_medium, vol, vx + 292, vy + 12, QH_INK, 245, 0);
    }
}

/* ------------------------------ 快捷控制页 ------------------------------ */

static void render_quick_bg(s3_hd_canvas_t *c, int xoff)
{
    draw_header_bg(c, xoff, "QUICK CONTROL · 本机", "快捷控制");

    int bx = sx(xoff, QUICK_BRIGHT_X);
    int by = QUICK_BRIGHT_Y;
    qh_card(c, bx, by, QUICK_BRIGHT_W, QUICK_BRIGHT_H, 16, true, true);

    qh_icon_sun(c, bx + 12, by + 16, 16, QH_BLUE, 235);
    qh_text(c, &ui_font_8_medium, "亮度", bx + 36, by + 5, QH_INK3, 240, 1);
    qh_cloud_divider(c, bx + 12, by + 41, 280, 150);

    int vx = sx(xoff, QUICK_VOL_X);
    int vy = QUICK_VOL_Y;
    qh_card(c, vx, vy, QUICK_VOL_W, QUICK_VOL_H, 16, true, true);
    qh_icon_speaker(c, vx + 12, vy + 9, 14, QH_BLUE, 230);
    qh_text(c, &ui_font_10_medium, "音量", vx + 34, vy + 7, QH_INK2, 255, 0);
}

static void render_quick_fg(s3_hd_canvas_t *c, const ui_qh_state_t *st, int xoff)
{
    int rx = sx(xoff, QUICK_ROTATE_X);
    int ry = QUICK_ROTATE_Y;
    int ax = sx(xoff, QUICK_AUTO_ROTATE_X);
    if (clip_hits(c, rx, ry, QUICK_ROTATE_W + 2 + QUICK_AUTO_ROTATE_W,
                  QUICK_ROTATE_H)) {
        char label[40];
        snprintf(label, sizeof(label), "旋转屏幕 %d°", st->rotation);
        s3_hd_fill_round_rect(c, rx, ry, QUICK_ROTATE_W, QUICK_ROTATE_H, 14, QH_CTA_BG);
        qh_stroke_round(c, rx, ry, QUICK_ROTATE_W, QUICK_ROTATE_H, 14, QH_BLUE, 70);
        qh_stroke_round(c, rx + 1, ry + 1, QUICK_ROTATE_W - 2, QUICK_ROTATE_H - 2,
                        13, QH_WHITE, 150);
        qh_text_center(c, &ui_font_8_medium, label, rx + QUICK_ROTATE_W / 2, ry + 9,
                       QH_BLUE_DEEP, 255, 0);
        qh_text(c, &ui_font_8_medium, "自动旋转", ax + 2, ry + 7, QH_INK2, 235, 0);
        qh_switch(c, ax + 36, ry + 4, st->auto_rotate, 255);
    }

    int bx = sx(xoff, QUICK_BRIGHT_X);
    int by = QUICK_BRIGHT_Y;
    if (clip_hits(c, bx + 12, by + 5, 290, 40)) {
        char val[16];
        snprintf(val, sizeof(val), "%d%%", st->brightness);
        qh_text(c, &ui_font_18_black, val, bx + 36, by + 15, QH_INK, 255, 0);
        qh_text_ellipsis(c, &ui_font_8_medium, st->ambient, bx + 88, by + 21, 110,
                         QH_INK3, 235, 0);

        qh_text_right(c, &ui_font_8_medium, "自动亮度", bx + 244, by + 12,
                      st->auto_available ? QH_INK2 : QH_INK3, 235, 0);
        qh_switch(c, bx + 252, by + 14, st->auto_on,
                  st->auto_available ? 255 : 97);
    }

    if (clip_hits(c, bx + 12, by + 48, 280, 45)) {
        qh_slider(c, bx + 12, by + 48, 280, st->brightness, st->auto_on,
                  st->dragging == 1);
    }

    int vx = sx(xoff, QUICK_VOL_X);
    int vy = QUICK_VOL_Y;
    if (clip_hits(c, vx + 34, vy + 5, 260, 12)) {
        char vol[8];
        snprintf(vol, sizeof(vol), "%d%%", st->volume);
        qh_text_right(c, &ui_font_10_medium, vol, vx + 292, vy + 5, QH_INK, 255, 0);
    }
    if (clip_hits(c, vx + 12, vy + 24, 280, 40)) {
        qh_slider(c, vx + 12, vy + 24, 280, st->volume, false, st->dragging == 2);
    }
}

/* ------------------------------ 米家设备页 ------------------------------ */

static void age_text(const ui_qh_state_t *st, char *buf, size_t len)
{
    if (st->stale) {
        snprintf(buf, len, "状态已过期 · 只读");
        return;
    }
    if (!st->home_valid || st->rows == 0) {
        snprintf(buf, len, "等待米家数据");
        return;
    }
    int64_t age = st->bridge_age_ms;
    if (age < 0 || age < 5000) {
        snprintf(buf, len, "米家桥 · 刚刚同步");
    } else if (age < 60000) {
        snprintf(buf, len, "米家桥 · %d 秒前", (int)(age / 1000));
    } else {
        snprintf(buf, len, "米家桥 · %d 分钟前", (int)(age / 60000));
    }
}

static void row_status(const ui_qh_state_t *st, const ui_qh_device_t *d,
                       const char **text, uint16_t *dot)
{
    if (st->stale) {
        *text = "只读 · 不可控制";
        *dot = QH_INK4;
    } else if (d->pending) {
        *text = "同步中…";
        *dot = QH_AMBER;
    } else {
        *text = d->power ? "在线 · 已开启" : "在线 · 已关闭";
        *dot = QH_GREEN;
    }
}

static void render_mijia_bg(s3_hd_canvas_t *c, int xoff, int rows)
{
    draw_header_bg(c, xoff, "MIJIA HOME · 米家桥", "米家设备");

    int lx = sx(xoff, MIJIA_LIST_X);
    int list_h = rows > 0 ? (12 + rows * MIJIA_ROW_H) : 64;
    qh_card(c, lx, MIJIA_LIST_Y, MIJIA_LIST_W, list_h, 16, true, true);
}

static void render_mijia_fg(s3_hd_canvas_t *c, const ui_qh_state_t *st, int xoff)
{
    char pill[24];
    uint16_t dot;
    if (st->stale) {
        snprintf(pill, sizeof(pill), "只读");
        dot = QH_AMBER;
    } else {
        snprintf(pill, sizeof(pill), "%d 在线", st->rows);
        dot = st->rows > 0 ? QH_GREEN : QH_INK4;
    }
    draw_header_fg(c, xoff, pill, dot);

    int lx = sx(xoff, MIJIA_LIST_X);
    if (clip_hits(c, lx, MIJIA_SUM_Y, 304, 20)) {
        char summary[48];
        age_text(st, summary, sizeof(summary));

        uint16_t sdot = st->stale ? QH_AMBER : (st->rows > 0 ? QH_GREEN : QH_INK4);
        uint16_t stext = st->stale ? QH_AMBER : QH_INK2;
        qh_dot(c, sx(xoff, 10), MIJIA_SUM_Y + 8, 5, sdot, 255);
        qh_text(c, &ui_font_8_medium, summary, sx(xoff, 20), MIJIA_SUM_Y + 2,
                stext, 245, 0);
        char count[24];
        snprintf(count, sizeof(count), "共 %d 台", st->rows);
        qh_text_right(c, &ui_font_8_medium, count, sx(xoff, 312), MIJIA_SUM_Y + 2,
                      QH_INK3, 235, 0);
    }

    int list_h = st->rows > 0 ? (12 + st->rows * MIJIA_ROW_H) : 64;
    if (st->rows == 0) {
        if (clip_hits(c, lx, MIJIA_LIST_Y, 304, list_h)) {
            qh_text_center(c, &ui_font_10_medium, "暂无可控设备", lx + 152,
                           MIJIA_LIST_Y + 24, QH_INK3, 235, 0);
        }
        return;
    }

    for (int i = 0; i < st->rows; i++) {
        int ry = MIJIA_LIST_Y + 6 + i * MIJIA_ROW_H;
        if (!clip_hits(c, lx + 8, ry, 300, 38)) {
            continue;
        }
        const ui_qh_device_t *d = &st->dev[i];
        if (i > 0) {
            s3_hd_blend_rect(c, lx + 34, ry, 260, 1, QH_BLUE_R, QH_BLUE_G, QH_BLUE_B, 32);
        }
        qh_icon_box(c, lx + 12, ry + 8, 28, 8, st->stale);
        qh_icon_device(c, lx + 16, ry + 12, 20, d->type,
                       st->stale ? QH_INK4 : QH_BLUE_DEEP,
                       st->stale ? 120 : 230);
        qh_text_dynamic(c, d->name, lx + 48, ry + 6, 190,
                        st->stale ? QH_INK2 : QH_INK, 255, 10);

        const char *status = "";
        uint16_t sdot2 = QH_INK4;
        row_status(st, d, &status, &sdot2);
        qh_dot(c, lx + 50, ry + 27, 4, sdot2, 255);
        qh_text(c, &ui_font_8_medium, status, lx + 58, ry + 21,
                st->stale ? QH_INK3 : (d->pending ? QH_AMBER : QH_INK2), 245, 0);

        uint8_t alpha = 255;
        if (st->stale) alpha = 87;
        else if (st->cmd_pending && !d->pending) alpha = 105;
        else if (d->pending) alpha = 140;
        qh_switch(c, lx + 258, ry + 12, d->power, alpha);
    }

    if (st->stale) {
        int bx = lx + 270;
        int by = MIJIA_LIST_Y + list_h - 16;
        if (clip_hits(c, bx, by, 28, 14)) {
            s3_hd_fill_round_rect(c, bx, by, 28, 14, 3, QH_BG);
            qh_stroke_round(c, bx, by, 28, 14, 3, QH_AMBER, 190);
            qh_text_center(c, &ui_font_8_medium, "只读", bx + 14, by + 2, QH_AMBER, 245, 0);
        }
    }
}

/* ------------------------------- 对外接口 ------------------------------- */

void ui_qh_pages_render_bg(s3_hd_canvas_t *c, ui_qh_page_t page,
                           int rows, int xoff)
{
    if (c == NULL || page <= UI_QH_PAGE_HOME || page >= UI_QH_PAGE_COUNT) {
        return;
    }
    s3_hd_fill_rect(c, xoff, 0, PAGE_W, PAGE_H, QH_BG);
    switch (page) {
    case UI_QH_PAGE_MUSIC: render_music_bg(c, xoff); break;
    case UI_QH_PAGE_QUICK: render_quick_bg(c, xoff); break;
    case UI_QH_PAGE_MIJIA: render_mijia_bg(c, xoff, rows); break;
    default: break;
    }
}

void ui_qh_pages_render_fg(s3_hd_canvas_t *c, ui_qh_page_t page,
                           const ui_qh_state_t *st, int xoff)
{
    if (c == NULL || st == NULL || page <= UI_QH_PAGE_HOME ||
        page >= UI_QH_PAGE_COUNT) {
        return;
    }
    switch (page) {
    case UI_QH_PAGE_MUSIC: render_music_fg(c, st, xoff); break;
    case UI_QH_PAGE_QUICK: render_quick_fg(c, st, xoff); break;
    case UI_QH_PAGE_MIJIA: render_mijia_fg(c, st, xoff); break;
    default: break;
    }
}

void ui_qh_pages_render(s3_hd_canvas_t *c, ui_qh_page_t page,
                        const ui_qh_state_t *st, int xoff)
{
    if (c == NULL || st == NULL || page <= UI_QH_PAGE_HOME ||
        page >= UI_QH_PAGE_COUNT) {
        return;
    }
    ui_qh_pages_render_bg(c, page, st->rows, xoff);
    ui_qh_pages_render_fg(c, page, st, xoff);
}

ui_qh_hit_t ui_qh_pages_hit(ui_qh_page_t page, int x, int y)
{
    ui_qh_hit_t hit = { UI_QH_TAP_NONE, -1 };
    if (page <= UI_QH_PAGE_HOME || page >= UI_QH_PAGE_COUNT) return hit;
    if (x >= 16 && x < 56 && y >= 18 && y < 58) {
        hit.action = UI_QH_TAP_BACK;
        return hit;
    }
    if (page == UI_QH_PAGE_MUSIC) {
        if (y >= 136 && y < 176) {
            if (x >= 156 && x < 196) hit.action = UI_QH_TAP_MUSIC_PREV;
            else if (x >= 204 && x < 244) hit.action = UI_QH_TAP_MUSIC_PLAY;
            else if (x >= 252 && x < 292) hit.action = UI_QH_TAP_MUSIC_NEXT;
        }
    } else if (page == UI_QH_PAGE_QUICK) {
        if (y >= QUICK_ROTATE_Y && y < QUICK_ROTATE_Y + QUICK_ROTATE_H) {
            if (x >= QUICK_ROTATE_X && x < QUICK_ROTATE_X + QUICK_ROTATE_W) {
                hit.action = UI_QH_TAP_ROTATE;
            } else if (x >= QUICK_AUTO_ROTATE_X &&
                       x < QUICK_AUTO_ROTATE_X + QUICK_AUTO_ROTATE_W) {
                hit.action = UI_QH_TAP_AUTO_ROTATE;
            }
        } else if (x >= 256 && x < 300 && y >= 68 && y < 108) {
            hit.action = UI_QH_TAP_AUTO;
        }
    } else if (page == UI_QH_PAGE_MIJIA) {
        int rows_y0 = MIJIA_LIST_Y + 2;
        if (x >= 264 && x < 304 && y >= rows_y0) {
            int row = (y - rows_y0) / MIJIA_ROW_H;
            if (row >= 0 && row < UI_QH_DEV_ROWS) {
                hit.action = UI_QH_TAP_MIJIA_SWITCH;
                hit.row = row;
            }
        }
    }
    return hit;
}

ui_qh_slider_t ui_qh_pages_slider_hit(ui_qh_page_t page, int x, int y)
{
    if (page == UI_QH_PAGE_MUSIC) {
        if (x >= 44 && x < 268 && y >= 192 && y < 232) return UI_QH_SLIDER_VOLUME;
    } else if (page == UI_QH_PAGE_QUICK) {
        if (x >= 20 && x < 300 && y >= 112 && y < 152) return UI_QH_SLIDER_BRIGHTNESS;
        if (x >= 20 && x < 300 && y >= 192 && y < 232) return UI_QH_SLIDER_VOLUME;
    }
    return UI_QH_SLIDER_NONE;
}

int ui_qh_pages_slider_value(ui_qh_page_t page, ui_qh_slider_t slider, int x)
{
    if (page == UI_QH_PAGE_MUSIC && slider == UI_QH_SLIDER_VOLUME) {
        return qh_slider_value(44, 224, x);
    }
    if (page == UI_QH_PAGE_QUICK && slider == UI_QH_SLIDER_BRIGHTNESS) {
        return qh_slider_value(20, 280, x);
    }
    if (page == UI_QH_PAGE_QUICK && slider == UI_QH_SLIDER_VOLUME) {
        return qh_slider_value(20, 280, x);
    }
    return 0;
}
