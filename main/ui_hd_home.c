/*
 * [Input] 320×240 RGB565 帧缓冲、P0 绘制原语、P4I 宠物帧、4bpp 中文字库、
 *         LVGL 触摸事件与 ui_intent 事件。
 * [Output] 青花瓷四页：黑底 Hero 白瓷包边 + 四张横滑预览卡 + 状态区；
 *          音乐 / 快捷控制 / 米家三张全屏自绘页。
 * [Pos] P0 渲染内核上的唯一像素入口；LVGL 只负责 flush/SPI、触摸分发
 *       与既有弹层（Toast、告警），不再参与首页/功能页像素绘制。
 * [Sync] 设计稿：02-设计文档/ui_qinghua_mockup.html + UI功能页设计_blue.md。
 */

#include "ui_hd_home.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "auto_als.h"

#include "s3_hd_render.h"
#include "ui_bitmap_font.h"
#include "ui_pet_frames.h"
#include "ui_qh_draw.h"
#include "ui_qh_lvtext.h"
#include "ui_qh_pages.h"
#include "ui_theme.h"
#include "ota_ui.h"
#include "ota_manager.h"

static const char *TAG = "hd_home";

/* ------------------------------- 版式常量 ------------------------------- */

#define SCR_W 320
#define SCR_H 240

#define HERO_X 8
#define HERO_Y 8
#define HERO_W 136
#define HERO_H 224
#define HERO_R 20

#define CARD_X 152
#define CARD_Y 8
#define CARD_W 160
#define CARD_H 116
#define CARD_R 16

#define STAT_X 152
#define STAT_Y 132
#define STAT_W 160
#define STAT_H 100
#define STAT_R 16

#define PET_X 20
#define PET_Y 72
#define PET_W 112
#define PET_H 121
#define PET_IDX_BYTES (PET_W * PET_H)

#define CARD_COUNT 4
#define DETAIL_Y 112
#define DETAIL_H (SCR_H - DETAIL_Y)

/* P0 只有 RGB565，先按设计 token 换算好，避免每帧再做颜色转换。 */
#define COL_BG      QH_BG
#define COL_WHITE   QH_WHITE
#define COL_DARK    QH_INK
#define COL_SECOND  QH_INK2
#define COL_THIRD   QH_INK3
#define COL_BLUE    QH_BLUE
#define COL_GREEN   QH_GREEN
#define COL_ORANGE  QH_AMBER
#define COL_RED     QH_RED
#define COL_TRACK   QH_TRACK
#define COL_SWITCH_OFF QH_SWITCH_OFF

#define CARD_DIRTY_X (CARD_X - 2)
#define CARD_DIRTY_Y (CARD_Y - 2)
#define CARD_DIRTY_W (CARD_W + 4)
#define CARD_DIRTY_H (CARD_H + 8)

#define HERO_DIRTY_X (HERO_X - 2)
#define HERO_DIRTY_Y (HERO_Y + 46)
#define HERO_DIRTY_W (HERO_W + 4)
#define HERO_DIRTY_H (HERO_H - 46 + 2)

/* 宠物 + 聆听环 + 气泡：固定脏区，覆盖呼吸/缩放/环的 4px 外扩。 */
#define PET_DIRTY_X 6
#define PET_DIRTY_Y 56
#define PET_DIRTY_W 140
#define PET_DIRTY_H 150

#define CAP_DIRTY_X 20
#define CAP_DIRTY_Y 192
#define CAP_DIRTY_W 112
#define CAP_DIRTY_H 34

#define STAT_DIRTY_X STAT_X
#define STAT_DIRTY_Y (STAT_Y + 20)
#define STAT_DIRTY_W STAT_W
#define STAT_DIRTY_H (STAT_H - 20)

/* --------------------------------- 状态 --------------------------------- */

typedef enum {
    PET_GROUP_IDLE = 0,
    PET_GROUP_WAITING,
    PET_GROUP_RUNNING,   /* 六态 running：素材未补，临时回退 waiting（§7.2） */
    PET_GROUP_WAVING,    /* 六态 waving：素材未补，临时回退 idle */
    PET_GROUP_FAILED,    /* 六态 failed：素材未补，临时回退 idle + 压暗 */
    PET_GROUP_JUMPING,
} pet_group_t;

static uint16_t *s_fb;
static uint8_t *s_pet_idx;
static s3_hd_canvas_t s_c;

/* 静态层缓存：青花瓷纹样（回纹/云纹/莲纹/阴影/卡片框）只画一次，
 * 每次脏区刷新先贴回对应背景，再只画动态元素。两张都在 PSRAM。 */
static uint16_t *s_bg;
static uint16_t *s_card_bg;
static ui_qh_page_t s_bg_page;
static int s_bg_rows;
static bool s_card_bg_ready;

typedef enum {
    LAYER_FULL = 0,
    LAYER_STATIC,
    LAYER_DYNAMIC,
} render_layer_t;
static render_layer_t s_layer = LAYER_FULL;
#define LAYER_HAS_STATIC()  (s_layer != LAYER_DYNAMIC)
#define LAYER_HAS_DYNAMIC() (s_layer != LAYER_STATIC)

/* 宠物 P4I 帧：同一帧只解压一次，呼吸缩放只重采样已解码索引。 */
static s3_hd_p4i_info_t s_pet_info;
static const uint8_t *s_pet_decoded_data;
static bool s_pet_decoded_ok;
static lv_img_dsc_t s_dsc;
static lv_obj_t *s_img;
static lv_obj_t *s_touch;
static lv_timer_t *s_tick;
static bool s_ready;
static bool s_tick_drew;
static uint32_t s_perf_frames;
static uint32_t s_perf_t0;

static ui_state_t s_state = UI_STATE_IDLE;
static bool s_online;
static bool s_airplay_active;
static bool s_music_playing;
static int s_music_pos;
static int s_music_dur;
static int s_volume = 70;
static int s_brightness = 100;
static bool s_auto_on = true;
static bool s_auto_available = true;
static bool s_auto_rotate = true;
static int s_rotation = 0;
static char s_ambient[32] = "环境光未知";
static uint32_t s_ambient_check_ms;
static uint32_t s_summary_check_ms;
static uint32_t s_music_tick_ms;
static char s_track[48];
static char s_artist[48];

/* 四页导航：首页是 Hub，另外三页是全屏子页；卡片横滑只选预览。 */
static ui_qh_page_t s_view = UI_QH_PAGE_HOME;
static bool s_page_anim;
static int s_page_shift;
static int s_page_anim_tag;
static ui_qh_slider_t s_drag_slider;
static uint32_t s_slider_post_ms;
static int s_slider_post_val = -1;

/* 模型只读副本：LVGL 线程内整体复制，不引用 home_model 内部数据。 */
static home_snapshot_t s_home;
static bool s_home_valid;
static bool s_card_dirty[CARD_COUNT];

/* 本地时间：未 SNTP 对时固定“--:--”，不显示写死的 08:42。 */
static bool s_clock_valid;
static int s_clock_min = -1;
static char s_clock_hm[8] = "--:--";
static uint32_t s_clock_check_ms;

static bool s_display_off;
static uint32_t s_pet_fail_until;
static char s_fail_text[32];

static int s_card;
static int s_card_dx;
static int s_card_anim_dir;
static int s_card_anim_tag;

static pet_group_t s_pet_group = PET_GROUP_IDLE;
static int s_pet_frame;
static uint32_t s_pet_frame_ms;
static uint32_t s_force_jump_until;
static uint32_t s_mood_until;
static pet_group_t s_mood_group = PET_GROUP_IDLE;
static uint16_t s_mood_interval_ms;
static uint8_t s_mood_dim;
static bool s_mood_active_last;
static uint32_t s_pet_glance_until;
static int s_pet_glance_dir;
static int s_pet_press_pm = 1000;
static uint32_t s_pet_press_until;
static int s_pet_last_pm = -1;

static bool s_bubble_on;
static uint32_t s_bubble_until;
static char s_bubble[64];

static bool s_pending_single;
static uint32_t s_pending_single_until;
static uint32_t s_last_tap_ms;
static lv_point_t s_last_tap;

static int32_t s_stat_target[3] = {92, 78, 64};
static int32_t s_stat_disp[3] = {920, 780, 640};

static bool s_detail_open;
static int s_detail_y = SCR_H;

static int s_mic_rms;
static int s_output_rms;

static bool s_pressed;
static lv_point_t s_press;
static uint32_t s_press_ms;
static bool s_long_fired;
static int s_gesture; /* 0=未定 1=横滑 2=纵向/取消 */
static int s_drag_dx;

/* ------------------------------- 基础绘制 ------------------------------- */

static inline int32_t tick_elapsed(uint32_t now, uint32_t then)
{
    return (int32_t)(now - then);
}

/* 显式截断 + 终止符：替换 strncpy，避免 -O2 的 stringop-truncation 告警。 */
static void copy_str(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        /* UTF-8 安全截断：不留下半个多字节字符。 */
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static uint16_t lerp565(uint16_t a, uint16_t b, int t, int total)
{
    if (total <= 0) {
        return a;
    }
    if (t < 0) {
        t = 0;
    }
    if (t > total) {
        t = total;
    }
    int ar = (a >> 11) & 0x1F, ag = (a >> 5) & 0x3F, ab = a & 0x1F;
    int br = (b >> 11) & 0x1F, bg = (b >> 5) & 0x3F, bb = b & 0x1F;
    int r = (ar * (total - t) + br * t) / total;
    int g = (ag * (total - t) + bg * t) / total;
    int bl = (ab * (total - t) + bb * t) / total;
    return (uint16_t)((r << 11) | (g << 5) | bl);
}

static bool clip_hits(int x, int y, int w, int h)
{
    if (!s_c.clip_on) {
        return true;
    }
    return x < s_c.clip_x1 && x + w > s_c.clip_x0 &&
           y < s_c.clip_y1 && y + h > s_c.clip_y0;
}

static void invalidate_area(int x, int y, int w, int h)
{
    if (!s_img) {
        return;
    }
    lv_area_t area;
    area.x1 = (lv_coord_t)x;
    area.y1 = (lv_coord_t)y;
    area.x2 = (lv_coord_t)(x + w - 1);
    area.y2 = (lv_coord_t)(y + h - 1);
    lv_obj_invalidate_area(s_img, &area);
}

/* 竖直渐变圆角块：按行裁掉圆角，避免盖住 Hero 的圆角。 */
static void fill_round_gradient(int x, int y, int w, int h, int r,
                                int grad_h, uint16_t top, uint16_t bottom)
{
    if (grad_h <= 0) {
        grad_h = 1;
    }
    for (int yy = 0; yy < h; yy++) {
        int inset = 0;
        if (yy < r) {
            float dy = (float)(r - yy);
            inset = r - (int)sqrtf((float)(r * r) - dy * dy);
        } else if (yy >= h - r) {
            float dy = (float)(yy - (h - r - 1));
            inset = r - (int)sqrtf((float)(r * r) - dy * dy);
        }
        int row_w = w - inset * 2;
        if (row_w <= 0) {
            continue;
        }
        uint16_t color = (yy < grad_h) ? lerp565(top, bottom, yy, grad_h) : bottom;
        s3_hd_fill_rect(&s_c, x + inset, y + yy, row_w, 1, color);
    }
}

static void blend_color(int x, int y, uint16_t color, uint8_t alpha)
{
    if (!alpha) {
        return;
    }
    uint8_t r = (uint8_t)(((color >> 11) & 0x1F) * 255 / 31);
    uint8_t g = (uint8_t)(((color >> 5) & 0x3F) * 255 / 63);
    uint8_t b = (uint8_t)((color & 0x1F) * 255 / 31);
    s3_hd_blend_px(&s_c, x, y, r, g, b, alpha);
}

/* 1px 圆角描边：直边 + 四角 1° 步进，避免再引一套抗锯齿线。 */
static void stroke_round_rect_color(int x, int y, int w, int h, int r, uint16_t color, uint8_t alpha)
{
    if (!alpha || w <= 1 || h <= 1) {
        return;
    }
    if (r > w / 2) {
        r = w / 2;
    }
    if (r > h / 2) {
        r = h / 2;
    }
    if (!r) {
        s3_hd_blend_rect(&s_c, x, y, w, 1, 0, 0, 0, alpha);
        s3_hd_blend_rect(&s_c, x, y + h - 1, w, 1, 0, 0, 0, alpha);
        return;
    }
    s3_hd_blend_rect(&s_c, x + r, y, w - r * 2, 1,
                     (uint8_t)(((color >> 11) & 0x1F) * 255 / 31),
                     (uint8_t)(((color >> 5) & 0x3F) * 255 / 63),
                     (uint8_t)((color & 0x1F) * 255 / 31), alpha);
    s3_hd_blend_rect(&s_c, x + r, y + h - 1, w - r * 2, 1,
                     (uint8_t)(((color >> 11) & 0x1F) * 255 / 31),
                     (uint8_t)(((color >> 5) & 0x3F) * 255 / 63),
                     (uint8_t)((color & 0x1F) * 255 / 31), alpha);
    s3_hd_blend_rect(&s_c, x, y + r, 1, h - r * 2,
                     (uint8_t)(((color >> 11) & 0x1F) * 255 / 31),
                     (uint8_t)(((color >> 5) & 0x3F) * 255 / 63),
                     (uint8_t)((color & 0x1F) * 255 / 31), alpha);
    s3_hd_blend_rect(&s_c, x + w - 1, y + r, 1, h - r * 2,
                     (uint8_t)(((color >> 11) & 0x1F) * 255 / 31),
                     (uint8_t)(((color >> 5) & 0x3F) * 255 / 63),
                     (uint8_t)((color & 0x1F) * 255 / 31), alpha);

    const int centers[4][2] = {
        {x + r, y + r},
        {x + w - r - 1, y + r},
        {x + r, y + h - r - 1},
        {x + w - r - 1, y + h - r - 1},
    };
    for (int deg = 0; deg <= 90; deg++) {
        float rad = (float)deg * 3.1415926f / 180.0f;
        float co = cosf(rad) * (float)(r - 1);
        float si = sinf(rad) * (float)(r - 1);
        blend_color(centers[0][0] - (int)co, centers[0][1] - (int)si, color, alpha);
        blend_color(centers[1][0] + (int)co, centers[1][1] - (int)si, color, alpha);
        blend_color(centers[2][0] - (int)co, centers[2][1] + (int)si, color, alpha);
        blend_color(centers[3][0] + (int)co, centers[3][1] + (int)si, color, alpha);
    }
}

static void draw_dot(int x, int y, int d, uint16_t color, uint8_t alpha)
{
    if (d <= 0) {
        return;
    }
    if (alpha >= 250) {
        s3_hd_fill_ellipse(&s_c, x + d / 2, y + d / 2, d / 2, d / 2, color);
    } else {
        uint8_t r = (uint8_t)(((color >> 11) & 0x1F) * 255 / 31);
        uint8_t g = (uint8_t)(((color >> 5) & 0x3F) * 255 / 63);
        uint8_t b = (uint8_t)((color & 0x1F) * 255 / 31);
        s3_hd_blend_ellipse(&s_c, x + d / 2, y + d / 2, d / 2, d / 2, r, g, b, alpha);
    }
}

/* 椭圆环：极坐标 1° 步进 + 2px 笔触。比按 bbox 全扫 sqrt 快一个量级，
 * 320×240 上 360 个采样点已足够连续，不会出现断环。 */
static void draw_ring(int cx, int cy, int rx, int ry, uint16_t color, uint8_t alpha)
{
    if (rx <= 0 || ry <= 0 || !alpha) {
        return;
    }
    for (int deg = 0; deg < 360; deg++) {
        float rad = (float)deg * 3.1415926f / 180.0f;
        int x = cx + (int)lrintf(cosf(rad) * (float)rx);
        int y = cy + (int)lrintf(sinf(rad) * (float)ry);
        blend_color(x, y, color, alpha);
        blend_color(x + 1, y, color, (uint8_t)(alpha * 3 / 4));
        blend_color(x, y + 1, color, (uint8_t)(alpha * 3 / 4));
    }
}

/* ------------------------------- 文案辅助 ------------------------------- */

static int text_width(const ui_font_t *font, const char *text, int tracking)
{
    return ui_font_text_width(font, text, tracking);
}

static void draw_text(const ui_font_t *font, const char *text, int x, int y,
                      uint16_t color, uint8_t alpha)
{
    ui_font_draw_text(&s_c, font, text, x, y, color, alpha, 0);
}

static void draw_text_tracked(const ui_font_t *font, const char *text, int x, int y,
                              uint16_t color, uint8_t alpha, int tracking)
{
    ui_font_draw_text(&s_c, font, text, x, y, color, alpha, tracking);
}

static void draw_text_center(const ui_font_t *font, const char *text, int cx, int y,
                             uint16_t color, uint8_t alpha)
{
    ui_font_draw_text_center(&s_c, font, text, cx, y, color, alpha, 0);
}

/* 超宽时用 UTF-8 安全截断 + "…"；max_w 为 0 表示不限。
 * Y1/Y2：统一走 ui_qh_draw 的边界校验实现，避免本地副本再次出现
 * “lead byte 后直接 +len”导致的越界读。 */
static void draw_text_ellipsis(const ui_font_t *font, const char *text, int x, int y,
                               int max_w, uint16_t color, uint8_t alpha)
{
    qh_text_ellipsis(&s_c, font, text, x, y, max_w, color, alpha, 0);
}

/* -------------------------------- 宠物 --------------------------------- */

static const ui_pet_frame_t *pet_group_frames(pet_group_t group, int *count, int *interval_ms)
{
    int pet_group_id = UI_PET_GROUP_IDLE;
    switch (group) {
    case PET_GROUP_WAITING:
    case PET_GROUP_RUNNING:
        pet_group_id = UI_PET_GROUP_WAITING;
        break;
    case PET_GROUP_JUMPING:
        pet_group_id = UI_PET_GROUP_JUMPING;
        break;
    case PET_GROUP_WAVING:
    case PET_GROUP_FAILED:
    case PET_GROUP_IDLE:
    default:
        pet_group_id = UI_PET_GROUP_IDLE;
        break;
    }
    return ui_pet_frames_group(pet_group_id, count, interval_ms);
}

static bool mood_anim_active(uint32_t now)
{
    return s_mood_until != 0 && tick_elapsed(now, s_mood_until) < 0 &&
           s_state == UI_STATE_IDLE;
}

static int pet_total_pm(uint32_t now)
{
    /* 呼吸 1.000 → 1.012 → 1.000，2.4s；按下再叠 0.96 回弹。 */
    float phase = (float)(now % 2400u) / 2400.0f;
    int breath = 1000 + (int)(12.0f * (0.5f - 0.5f * cosf(phase * 6.2831853f)));
    int target = tick_elapsed(now, s_pet_press_until) < 0 ? 960 : 1000;
    if (s_pet_press_pm < target) {
        s_pet_press_pm += (target - s_pet_press_pm) / 4 + 1;
        if (s_pet_press_pm > target) {
            s_pet_press_pm = target;
        }
    } else if (s_pet_press_pm > target) {
        s_pet_press_pm -= (s_pet_press_pm - target) / 4 + 1;
        if (s_pet_press_pm < target) {
            s_pet_press_pm = target;
        }
    }
    return breath * s_pet_press_pm / 1000;
}

/* 宠物资源缺失/损坏时的静态占位：不依赖 LittleFS/P4I，始终可画。 */
static void draw_pet_placeholder(int x, int y, int w, int h)
{
    int r = w / 4;
    if (r < 4) r = 4;
    s3_hd_blend_round_rect(&s_c, x, y, w, h, r, 126, 159, 203, 22);
    s3_hd_blend_ellipse(&s_c, x + w / 2, y + h * 34 / 100,
                        w * 24 / 100, h * 20 / 100, 126, 159, 203, 70);
    s3_hd_blend_round_rect(&s_c, x + w * 30 / 100, y + h * 52 / 100,
                           w * 40 / 100, h * 34 / 100, w / 10, 126, 159, 203, 55);
    s3_hd_blend_round_rect(&s_c, x + w / 2 - w / 8, y + h * 28 / 100,
                           w / 4, h * 3 / 100, 2, 255, 255, 255, 40);
}

static void draw_pet(uint32_t now)
{
    if (!clip_hits(PET_X - 6, PET_Y - 6, PET_W + 12, PET_H + 12)) {
        return;
    }
    int pm = pet_total_pm(now);
    int w = PET_W * pm / 1000;
    int h = PET_H * pm / 1000;
    if (w < 8 || h < 8) {
        return;
    }
    int x = PET_X + (PET_W - w) / 2;
    int y = PET_Y + (PET_H - h) / 2;
    if (tick_elapsed(now, s_pet_glance_until) < 0) {
        x += s_pet_glance_dir * 4;
    }
    int count;
    int interval;
    const ui_pet_frame_t *frames = pet_group_frames(s_pet_group, &count, &interval);
    (void)interval;
    if (s_pet_frame < 0 || s_pet_frame >= count) {
        s_pet_frame = 0;
    }
    const ui_pet_frame_t *frame = &frames[s_pet_frame];
    if (!frame->data) {
        s_pet_decoded_ok = false;
        s_pet_decoded_data = NULL;
    } else if (s_pet_decoded_data != frame->data) {
        s_pet_decoded_ok =
            s3_hd_p4i_info(frame->data, frame->size, &s_pet_info) &&
            s3_hd_p4i_decode(frame->data, frame->size, s_pet_idx, PET_IDX_BYTES);
        s_pet_decoded_data = s_pet_decoded_ok ? frame->data : NULL;
    }
    if (s_pet_decoded_ok) {
        s3_hd_draw_p4i_prepared(&s_c, &s_pet_info, s_pet_idx, x, y, w, h);
    } else {
        static bool logged;
        draw_pet_placeholder(x, y, w, h);
        if (!logged) {
            ESP_LOGW(TAG, "pet frame unavailable/corrupt, using static placeholder (group=%d)",
                     (int)s_pet_group);
            logged = true;
        }
    }
    if (!s_online || s_state == UI_STATE_ALERT || s_pet_group == PET_GROUP_FAILED) {
        uint8_t dim = (s_pet_group == PET_GROUP_FAILED) ? 78 : 48;
        s3_hd_blend_rect(&s_c, x, y, w, h, 0, 0, 0, dim);
    } else if (mood_anim_active(now) && s_mood_dim > 0) {
        s3_hd_blend_rect(&s_c, x, y, w, h, 0, 0, 0, s_mood_dim);
    }
}

/* ------------------------------- Hero 区 -------------------------------- */

static const char *capsule_text(void)
{
    if (s_state == UI_STATE_ALERT) {
        return "安全告警";
    }
    if (s_pet_fail_until && tick_elapsed(lv_tick_get(), s_pet_fail_until) < 0) {
        return s_fail_text[0] ? s_fail_text : "出错了";
    }
    if (!s_online) {
        return "离线待机";
    }
    switch (s_state) {
    case UI_STATE_LISTENING: return "正在聆听…";
    case UI_STATE_THINKING:  return "正在思考…";
    case UI_STATE_SPEAKING:  return "小安在说话";
    default:                 return "轻触唤醒";
    }
}

static void draw_capsule(void)
{
    const int x = 18;
    const int y = 201;
    const int w = 116;
    const int h = 22;
    if (LAYER_HAS_STATIC()) {
        s3_hd_blend_round_rect(&s_c, x, y, w, h, h / 2, 126, 159, 203, 34);
        stroke_round_rect_color(x, y, w, h, h / 2, QH_BLUE_LIGHT, 70);
        stroke_round_rect_color(x + 1, y + 1, w - 2, h - 2, h / 2 - 1, COL_WHITE, 24);
    }
    if (!LAYER_HAS_DYNAMIC() || !clip_hits(x, y, w, h)) {
        return;
    }

    const char *text = capsule_text();
    int tw = text_width(&ui_font_10_medium, text, 0);
    const int bars_w = 3 * 2 + 2 * 2;
    const int gap = 5;
    int content_w = bars_w + gap + tw;
    int bx = x + (w - content_w) / 2;
    int base_y = y + h / 2;
    for (int i = 0; i < 3; i++) {
        int bh = (i == 1) ? 9 : (i == 0 ? 5 : 7);
        s3_hd_fill_rect(&s_c, bx + i * 4, base_y - bh / 2, 2, bh, QH_BLUE_LIGHT);
    }
    draw_text(&ui_font_10_medium, text, bx + bars_w + gap, y + 3, QH_BLUE_LIGHT, 238);
}

static void draw_pet_effect(uint32_t now);

static void draw_hero(uint32_t now)
{
    if (!clip_hits(HERO_X - 3, HERO_Y - 2, HERO_W + 6, HERO_H + 6)) {
        return;
    }
    if (LAYER_HAS_STATIC()) {
        /* 4px 白瓷包边 + 四角莲纹，把黑底宠物帧融进青花体系。 */
        qh_card(&s_c, HERO_X, HERO_Y, HERO_W, HERO_H, HERO_R, true, false);

        const int ix = HERO_X + 4;
        const int iy = HERO_Y + 4;
        const int iw = HERO_W - 8;
        const int ih = HERO_H - 8;
        fill_round_gradient(ix, iy, iw, ih, 16, ih * 30 / 100, 0x10C5, 0x0000);
        stroke_round_rect_color(ix, iy, iw, ih, 16, QH_BLUE_LIGHT, 62);
        s3_hd_blend_ellipse(&s_c, ix + iw / 2, iy + ih * 48 / 100, 62, 76,
                            126, 159, 203, 20);
        /* 角饰画在黑底之上，白瓷包边与黑卡之间保留一圈青花线。 */
        qh_corner(&s_c, HERO_X + 3, HERO_Y + 3, 12, 0, 150);
        qh_corner(&s_c, HERO_X + HERO_W - 15, HERO_Y + 3, 12, 1, 150);
        qh_corner(&s_c, HERO_X + HERO_W - 15, HERO_Y + HERO_H - 15, 12, 2, 150);
        qh_corner(&s_c, HERO_X + 3, HERO_Y + HERO_H - 15, 12, 3, 150);

        /* 眉标 / 名称 / 等级 */
        draw_text_tracked(&ui_font_8_medium, "XIAOAN", 20, 17, QH_BLUE_LIGHT, 205, 1);
        draw_text(&ui_font_18_black, "小安", 20, 25, COL_WHITE, 255);

        s3_hd_blend_round_rect(&s_c, 99, 29, 38, 16, 5, 126, 159, 203, 38);
        stroke_round_rect_color(99, 29, 38, 16, 5, QH_BLUE_LIGHT, 56);
        draw_text_center(&ui_font_8_medium, "Lv.12", 118, 33, QH_BLUE_LIGHT, 235);
    }

    if (LAYER_HAS_DYNAMIC()) {
        if (clip_hits(19, 49, 160, 18)) {
            uint16_t dot_color = !s_online ? QH_INK4 : (s_state == UI_STATE_ALERT ? COL_RED : COL_GREEN);
            draw_dot(20, 57, 5, dot_color, 255);
            char status[40];
            snprintf(status, sizeof(status), "心情 %d · %s",
                     (int)s_stat_target[0], s_online ? "在线" : "离线");
            draw_text(&ui_font_10_medium, status, 29, 51, COL_WHITE, 205);
        }
        draw_pet(now);
        draw_pet_effect(now);
        if (clip_hits(20, 183, 104, 14)) {
            qh_cloud_divider(&s_c, 20, 187, 104, 118);
        }
    }

    draw_capsule();
}

static void draw_pet_effect(uint32_t now)
{
    if (!clip_hits(PET_DIRTY_X, PET_DIRTY_Y, PET_DIRTY_W, PET_DIRTY_H)) {
        return;
    }
    bool ring = s_online && (s_state == UI_STATE_LISTENING ||
                             s_state == UI_STATE_THINKING ||
                             s_state == UI_STATE_SPEAKING);
    if (ring) {
        float phase = (float)(now % 1400u) / 1400.0f;
        float scale = 0.92f + 0.14f * phase;
        uint16_t color = s_state == UI_STATE_LISTENING ? COL_GREEN :
                         s_state == UI_STATE_THINKING ? COL_ORANGE : COL_BLUE;
        uint8_t alpha;
        if (s_state == UI_STATE_THINKING) {
            alpha = 120;
        } else if (s_state == UI_STATE_LISTENING) {
            alpha = (uint8_t)((1.0f - phase) * (110.0f + (float)s_mic_rms * 0.8f));
        } else {
            alpha = (uint8_t)((1.0f - phase) * (110.0f + (float)s_output_rms * 0.9f));
        }
        draw_ring(HERO_X + HERO_W / 2, PET_Y + PET_H / 2,
                  (int)(65.0f * scale), (int)(69.0f * scale), color, alpha);
    }

    if (s_bubble_on && tick_elapsed(now, s_bubble_until) < 0 && s_bubble[0]) {
        int tw = text_width(&ui_font_10_medium, s_bubble, 0);
        int bw = tw + 18;
        if (bw > 116) {
            bw = 116;
        }
        int bx = HERO_X + (HERO_W - bw) / 2;
        int by = 168;
        s3_hd_blend_round_rect(&s_c, bx, by, bw, 22, 11, 0, 0, 0, 190);
        stroke_round_rect_color(bx, by, bw, 22, 11, COL_WHITE, 40);
        draw_text_ellipsis(&ui_font_10_medium, s_bubble, bx + 9, by + 4, bw - 18,
                           COL_WHITE, 235);
    }
}

/* ------------------------------- 卡片区 -------------------------------- */

static bool env_is_stale(void)
{
    if (!s_home_valid || s_home.environment.received_ms <= 0) return false;
    int64_t age = esp_timer_get_time() / 1000 - s_home.environment.received_ms;
    return age > 180000;
}

static void env_line(char *buf, size_t len)
{
    if (!s_home_valid || s_home.environment.received_ms <= 0 ||
        s_home.environment.all_zero ||
        (s_home.environment.valid_mask &
         (HOME_ENV_TEMPERATURE | HOME_ENV_HUMIDITY | HOME_ENV_COMFORT)) == 0) {
        snprintf(buf, len, "环境未知");
        return;
    }
    const home_environment_t *e = &s_home.environment;
    char temp[24] = "--°C";
    if (e->valid_mask & HOME_ENV_TEMPERATURE) {
        snprintf(temp, sizeof(temp), "%.1f°C", (double)e->temperature);
    }
    const char *suffix = "";
    if (env_is_stale()) {
        suffix = " · 过期";
    } else if (e->partial) {
        suffix = " · 部分";
    } else if (s_home.health.butler == HOME_SERVICE_OFFLINE) {
        suffix = " · 缓存";
    }
    if (e->valid_mask & HOME_ENV_COMFORT && e->comfort[0]) {
        snprintf(buf, len, "%s · %s%s", temp, e->comfort, suffix);
    } else if (e->valid_mask & HOME_ENV_HUMIDITY) {
        snprintf(buf, len, "%s · %.0f%%%s", temp, (double)e->humidity, suffix);
    } else {
        snprintf(buf, len, "%s%s", temp, suffix);
    }
}

static const char *greeting_text(void)
{
    if (!s_clock_valid) return "未对时";
    int hh = s_clock_min / 60;
    if (hh >= 5 && hh < 11) return "早上好";
    if (hh >= 11 && hh < 13) return "中午好";
    if (hh >= 13 && hh < 18) return "下午好";
    return "晚上好";
}

static bool device_stale(void)
{
    if (!s_home_valid || s_home.health.bridge_last_seen_ms <= 0) return false;
    int64_t age = esp_timer_get_time() / 1000 - s_home.health.bridge_last_seen_ms;
    return age > 180000;
}

static int device_online_count(void)
{
    int n = 0;
    if (!s_home_valid) return 0;
    for (int i = 0; i < HOME_DEVICE_SLOTS; i++) {
        const home_device_t *d = &s_home.devices[i];
        if (d->present && d->power_known) n++;
    }
    return n;
}

static const home_device_t *first_known_device(void)
{
    if (!s_home_valid) return NULL;
    for (int i = 0; i < HOME_DEVICE_SLOTS; i++) {
        if (s_home.devices[i].present && s_home.devices[i].power_known) {
            return &s_home.devices[i];
        }
    }
    return NULL;
}

/* pending 期间只展示最近一次 sensor 回读值，不把 provisional 目标当已生效。 */
static bool device_display_power(const home_device_t *d)
{
    return (d->pending && d->confirmed_known) ? d->confirmed_power : d->power;
}

static void draw_card_kicker(int x, const char *text, uint16_t dot_color)
{
    if (!LAYER_HAS_DYNAMIC() || !clip_hits(x + 8, CARD_Y + 7, 130, 20)) {
        return;
    }
    draw_dot(x + 14, CARD_Y + 13, 4, dot_color, 255);
    draw_text(&ui_font_8_medium, text, x + 21, CARD_Y + 9, QH_INK3, 238);
}

static void draw_indicator(int x)
{
    if (!LAYER_HAS_DYNAMIC() ||
        !clip_hits(x + CARD_W - 70, CARD_Y + 10, 64, 12)) {
        return;
    }
    /* 4 段：活动段 8×4，其余 4×4，间距 3，右缘距卡边 13。 */
    const int total = 8 + 3 * 4 + 3 * 3;
    int left = x + CARD_W - 13 - total;
    for (int i = 0; i < CARD_COUNT; i++) {
        int w = (i == s_card) ? 8 : 4;
        if (i == s_card) {
            s3_hd_fill_round_rect(&s_c, left, CARD_Y + 14, w, 4, 2, QH_BLUE);
        } else {
            s3_hd_blend_round_rect(&s_c, left, CARD_Y + 14, w, 4, 2,
                                   34, 85, 164, 48);
        }
        left += w + 3;
    }
}

static void draw_card_icon(int x, int kind)
{
    if (LAYER_HAS_STATIC()) {
        qh_icon_box(&s_c, x + 14, CARD_Y + 26, 30, 9, false);
    }
    if (!LAYER_HAS_DYNAMIC() ||
        !clip_hits(x + 14, CARD_Y + 26, 30, 30)) {
        return;
    }
    int ix = x + 20;
    int iy = CARD_Y + 32;
    if (kind == 0) {
        qh_icon_sun(&s_c, ix, iy, 18, QH_BLUE_DEEP, 235);
    } else if (kind == 1) {
        qh_icon_plate(&s_c, ix, iy, 18, QH_BLUE_DEEP, 235);
    } else if (kind == 2) {
        qh_icon_tune(&s_c, ix, iy, 18, QH_BLUE_DEEP, 235);
    } else {
        const home_device_t *d = first_known_device();
        qh_icon_device(&s_c, ix, iy, 18, d ? d->type : NULL, QH_BLUE_DEEP, 235);
    }
}

static void draw_card_cta(int x, const char *text)
{
    if (LAYER_HAS_STATIC()) {
        s3_hd_fill_round_rect(&s_c, x + 14, CARD_Y + 78, 132, 26, 13, QH_CTA_BG);
        qh_stroke_round(&s_c, x + 14, CARD_Y + 78, 132, 26, 13, QH_BLUE, 46);
        qh_stroke_round(&s_c, x + 15, CARD_Y + 79, 130, 24, 12, QH_WHITE, 130);
    }
    if (!LAYER_HAS_DYNAMIC() ||
        !clip_hits(x + 14, CARD_Y + 78, 132, 26)) {
        return;
    }
    qh_text(&s_c, &ui_font_10_medium, text, x + 23, CARD_Y + 84, QH_BLUE_DEEP, 255, 0);
    qh_text(&s_c, &ui_font_10_medium, "›", x + 134, CARD_Y + 82, QH_BLUE_DEEP, 230, 0);
}

static void draw_card_greeting(int x)
{
    char kick[32];
    snprintf(kick, sizeof(kick), "现在 · %s", s_clock_hm);
    draw_card_kicker(x, kick, s_online ? QH_BLUE : QH_INK4);
    draw_card_icon(x, 0);
    if (LAYER_HAS_DYNAMIC() && clip_hits(x + 50, CARD_Y + 26, 100, 18)) {
        draw_text_ellipsis(&ui_font_18_black, greeting_text(), x + 50, CARD_Y + 26,
                           96, QH_INK, 255);
    }
    if (LAYER_HAS_DYNAMIC() &&
        clip_hits(x + 14, CARD_Y + 55, CARD_W - 28, 16)) {
        char env[64];
        env_line(env, sizeof(env));
        qh_text_dynamic(&s_c, env, x + 14, CARD_Y + 55, CARD_W - 28, QH_INK2, 255, 12);
    }
    draw_card_cta(x, "看看小安");
}

static void draw_card_music(int x)
{
    const char *kick = "AIRPLAY · 待连接";
    uint16_t dot = QH_INK4;
    if (s_airplay_active) {
        if (s_music_playing) {
            kick = "AIRPLAY · 正在播放";
            dot = QH_GREEN;
        } else if (s_track[0] == '\0' && s_music_dur <= 0) {
            kick = "AIRPLAY · 连接中";
            dot = QH_AMBER;
        } else {
            kick = "AIRPLAY · 已暂停";
            dot = QH_INK4;
        }
    }
    draw_card_kicker(x, kick, dot);
    draw_card_icon(x, 1);

    if (LAYER_HAS_DYNAMIC() && clip_hits(x + 50, CARD_Y + 26, 100, 18)) {
        const char *title = !s_airplay_active ? "未连接"
                            : (s_track[0] ? s_track
                                          : (s_music_dur > 0 ? "未命名曲目" : "正在连接…"));
        qh_text_dynamic(&s_c, title, x + 50, CARD_Y + 26, 96, QH_INK, 255, 18);
    }
    if (LAYER_HAS_DYNAMIC() &&
        clip_hits(x + 14, CARD_Y + 55, CARD_W - 28, 16)) {
        char body[96];
        if (s_airplay_active) {
            int pos = s_music_pos > 0 ? s_music_pos : 0;
            if (s_music_dur > 0 && pos > s_music_dur) pos = s_music_dur;
            if (!s_track[0] && s_music_dur <= 0) {
                snprintf(body, sizeof(body), "%s", "正在连接…");
            } else {
                snprintf(body, sizeof(body), "%s · %02d:%02d",
                         s_artist[0] ? s_artist : "AirPlay", pos / 60, pos % 60);
            }
        } else {
            snprintf(body, sizeof(body), "在 iPhone 上选择 AirPlay");
        }
        qh_text_dynamic(&s_c, body, x + 14, CARD_Y + 55, CARD_W - 28, QH_INK2, 255, 10);
    }
    draw_card_cta(x, "打开播放器");
}

static void draw_card_quick(int x)
{
    draw_card_kicker(x, "QUICK · 本机", QH_BLUE);
    draw_card_icon(x, 2);
    if (LAYER_HAS_DYNAMIC() && clip_hits(x + 50, CARD_Y + 26, 100, 18)) {
        draw_text(&ui_font_18_black, "快捷控制", x + 50, CARD_Y + 26, QH_INK, 255);
    }
    if (LAYER_HAS_DYNAMIC() &&
        clip_hits(x + 14, CARD_Y + 55, CARD_W - 28, 16)) {
        char body[64];
        snprintf(body, sizeof(body), "亮度 %d%% · 音量 %d%%", s_brightness, s_volume);
        draw_text_ellipsis(&ui_font_10_medium, body, x + 14, CARD_Y + 55,
                           CARD_W - 28, QH_INK2, 255);
    }
    draw_card_cta(x, "打开控制");
}

static void draw_card_mijia(int x)
{
    int n = device_online_count();
    bool stale = !s_online || device_stale() ||
                 (s_home_valid && (s_home.health.mqtt != HOME_SERVICE_ONLINE ||
                                   s_home.health.bridge != HOME_SERVICE_ONLINE));
    char kick[32];
    uint16_t dot = QH_INK4;
    if (!s_home_valid) {
        snprintf(kick, sizeof(kick), "MIJIA · 等待");
    } else if (stale) {
        snprintf(kick, sizeof(kick), "MIJIA · 只读");
        dot = QH_AMBER;
    } else {
        snprintf(kick, sizeof(kick), "MIJIA · %d 在线", n);
        dot = n > 0 ? QH_GREEN : QH_INK4;
    }
    draw_card_kicker(x, kick, dot);
    draw_card_icon(x, 3);
    if (LAYER_HAS_DYNAMIC() && clip_hits(x + 50, CARD_Y + 26, 100, 18)) {
        draw_text(&ui_font_18_black, "米家设备", x + 50, CARD_Y + 26, QH_INK, 255);
    }
    if (LAYER_HAS_DYNAMIC() &&
        clip_hits(x + 14, CARD_Y + 55, CARD_W - 28, 16)) {
        const home_device_t *d = first_known_device();
        char body[160];
        if (d) {
            snprintf(body, sizeof(body), "%.80s · %s", d->name,
                     device_display_power(d) ? "已开启" : "已关闭");
        } else {
            snprintf(body, sizeof(body), "等待米家数据");
        }
        qh_text_dynamic(&s_c, body, x + 14, CARD_Y + 55, CARD_W - 28, QH_INK2, 255, 10);
    }
    draw_card_cta(x, "管理设备");
}

static void draw_card(int index, int x)
{
    if (!clip_hits(x - 3, CARD_Y - 2, CARD_W + 6, CARD_H + 8)) {
        return;
    }
    if (LAYER_HAS_STATIC()) {
        qh_card(&s_c, x, CARD_Y, CARD_W, CARD_H, CARD_R, true, true);
    }
    draw_indicator(x);
    switch (index) {
    case 0: draw_card_greeting(x); break;
    case 1: draw_card_music(x); break;
    case 2: draw_card_quick(x); break;
    default: draw_card_mijia(x); break;
    }
}

static void draw_cards(void)
{
    if (s_card_dx == 0) {
        draw_card(s_card, CARD_X);
        return;
    }
    draw_card(s_card, CARD_X + s_card_dx);
    if (s_card_dx < 0) {
        if (s_card + 1 < CARD_COUNT) {
            draw_card(s_card + 1, CARD_X + s_card_dx + CARD_W);
        }
    } else if (s_card - 1 >= 0) {
        draw_card(s_card - 1, CARD_X + s_card_dx - CARD_W);
    }
}

/* -------------------------------- 状态区 -------------------------------- */

static uint16_t stat_color(int i)
{
    return i == 0 ? QH_BLUE : (i == 1 ? QH_BLUE_MID : QH_BLUE_SOFT);
}

static void draw_status(uint32_t now)
{
    if (!clip_hits(STAT_X - 2, STAT_Y - 2, STAT_W + 4, STAT_H + 8)) {
        return;
    }
    (void)now;
    if (LAYER_HAS_STATIC()) {
        qh_card(&s_c, STAT_X, STAT_Y, STAT_W, STAT_H, STAT_R, true, true);

        draw_text(&ui_font_10_medium, "小安的状态", STAT_X + 12, STAT_Y + 8,
                  COL_DARK, 255);
        qh_cloud_divider(&s_c, STAT_X + 12, STAT_Y + 24, STAT_W - 24, 145);
    }

    if (LAYER_HAS_DYNAMIC() && clip_hits(STAT_X + 100, STAT_Y + 4, 60, 20)) {
        uint16_t on_color = !s_online ? QH_INK4 : (s_state == UI_STATE_ALERT ? COL_RED : COL_GREEN);
        draw_dot(STAT_X + 122, STAT_Y + 13, 5, on_color, 255);
        qh_text_right(&s_c, &ui_font_8_medium, s_online ? "在线" : "离线",
                      STAT_X + STAT_W - 12, STAT_Y + 9, on_color, 255, 0);
    }

    static const char *labels[3] = {"心情", "精力", "饱食"};
    for (int i = 0; i < 3; i++) {
        int ry = STAT_Y + 34 + i * 17;
        const int track_x = STAT_X + 38;
        const int track_w = 88;
        if (LAYER_HAS_STATIC()) {
            draw_text(&ui_font_10_medium, labels[i], STAT_X + 12, ry, COL_SECOND, 255);
            s3_hd_fill_round_rect(&s_c, track_x, ry + 6, track_w, 4, 2, COL_TRACK);
        }
        if (LAYER_HAS_DYNAMIC() &&
            clip_hits(STAT_X + 28, ry, STAT_W - 36, 16)) {
            int value = (int)s_stat_disp[i];
            if (value < 0) value = 0;
            if (value > 1000) value = 1000;
            int fill = track_w * value / 1000;
            if (fill > 0) {
                s3_hd_fill_round_rect(&s_c, track_x, ry + 6, fill, 4, 2, stat_color(i));
            }

            char buf[16];
            snprintf(buf, sizeof(buf), "%d", (int)((s_stat_disp[i] + 5) / 10));
            qh_text_right(&s_c, &ui_font_10_medium, buf, STAT_X + STAT_W - 12, ry,
                          COL_DARK, 255, 0);
        }
    }
}

/* ------------------------------- 详情层 -------------------------------- */

static void draw_detail(void)
{
    s3_hd_blend_rect(&s_c, 0, 0, SCR_W, SCR_H, 0, 0, 0, 90);
    int y = s_detail_y;
    if (y >= SCR_H) {
        return;
    }
    qh_card(&s_c, 8, y, SCR_W - 16, DETAIL_H + 12, 18, true, true);
    draw_text(&ui_font_18_black, "状态详情", 24, y + 12, COL_DARK, 255);
    s3_hd_fill_round_rect(&s_c, 198, y + 10, 102, 30, 12, QH_BLUE_MIST);
    qh_stroke_round(&s_c, 198, y + 10, 102, 30, 12, QH_BLUE, 90);
    draw_text_center(&ui_font_8_medium, "检查更新", 249, y + 19, QH_BLUE_DEEP, 255);
    qh_text_dynamic(&s_c, "心情：被摸摸和陪伴会上升", 24, y + 44, 280, COL_SECOND, 255, 12);
    qh_text_dynamic(&s_c, "精力：休息后会慢慢恢复", 24, y + 66, 280, COL_SECOND, 255, 12);
    qh_text_dynamic(&s_c, "饱食：记得按时投喂小安", 24, y + 88, 280, COL_SECOND, 255, 12);
    draw_text_center(&ui_font_8_medium, "轻触任意处关闭", SCR_W / 2, y + 112,
                     COL_THIRD, 255);
}

/* ------------------------------- 场景合成 ------------------------------- */

static void build_page_state(ui_qh_state_t *st)
{
    memset(st, 0, sizeof(*st));
    st->online = s_online;
    st->home_valid = s_home_valid;
    st->mqtt_online = s_home_valid && s_home.health.mqtt == HOME_SERVICE_ONLINE;
    st->bridge_online = s_home_valid && s_home.health.bridge == HOME_SERVICE_ONLINE;
    st->stale = !s_online || device_stale() ||
                (s_home_valid && (s_home.health.mqtt != HOME_SERVICE_ONLINE ||
                                  s_home.health.bridge != HOME_SERVICE_ONLINE));
    st->bridge_age_ms = (s_home_valid && s_home.health.bridge_last_seen_ms > 0)
                            ? (esp_timer_get_time() / 1000 - s_home.health.bridge_last_seen_ms)
                            : -1;

    st->airplay_active = s_airplay_active;
    st->playing = s_music_playing;
    copy_str(st->track, sizeof(st->track), s_track);
    copy_str(st->artist, sizeof(st->artist), s_artist);
    st->pos_sec = s_music_pos;
    st->dur_sec = s_music_dur;

    st->volume = s_volume;
    st->brightness = s_brightness;
    st->auto_on = s_auto_on;
    st->auto_available = s_auto_available;
    st->auto_rotate = s_auto_rotate;
    st->rotation = s_rotation;
    st->dragging = (uint8_t)s_drag_slider;
    copy_str(st->ambient, sizeof(st->ambient), s_ambient);

    st->rows = 0;
    for (int i = 0; i < HOME_DEVICE_SLOTS; i++) {
        const home_device_t *d = &s_home.devices[i];
        if (!s_home_valid || !d->present || !d->power_known) continue;
        if (st->rows >= UI_QH_DEV_ROWS) break;
        ui_qh_device_t *out = &st->dev[st->rows++];
        out->present = true;
        out->power_known = true;
        out->power = device_display_power(d);
        out->pending = d->pending;
        out->slot = i;
        out->generation = d->generation;
        copy_str(out->name, sizeof(out->name), d->name);
        copy_str(out->type, sizeof(out->type), d->type);
        if (d->pending) st->cmd_pending = true;
    }
}

static void clamp_rect(int *x, int *y, int *w, int *h)
{
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > SCR_W) *w = SCR_W - *x;
    if (*y + *h > SCR_H) *h = SCR_H - *y;
    if (*w < 0) *w = 0;
    if (*h < 0) *h = 0;
}

/* --------------------------- 静态层缓存/合成 ---------------------------- */

/* 主页静态层 = 白瓷底 + Hero 瓷卡/渐变/角饰/标题 + 状态区瓷卡/标题/轨道。
 * 四张预览卡共用同一张静态卡框，滑动时按 x 偏移贴图，不重复画莲纹/阴影。 */
static void build_home_bg(void)
{
    s3_hd_canvas_t saved_c = s_c;
    render_layer_t saved_layer = s_layer;
    if (!s3_hd_canvas_init(&s_c, s_bg, SCR_W, SCR_H, SCR_W)) {
        s_c = saved_c;
        return;
    }
    s3_hd_fill_rect(&s_c, 0, 0, SCR_W, SCR_H, COL_BG);
    s_layer = LAYER_STATIC;
    uint32_t now = lv_tick_get();
    draw_hero(now);
    draw_status(now);
    s_layer = saved_layer;
    s_c = saved_c;
}

static void build_card_bg(void)
{
    s3_hd_canvas_t c;
    if (!s3_hd_canvas_init(&c, s_card_bg, CARD_DIRTY_W, CARD_DIRTY_H, CARD_DIRTY_W)) {
        return;
    }
    /* tile 原点对齐 CARD_DIRTY_X/Y，卡片本体位于局部 (2,2)。 */
    const int x = 2;
    const int y = 2;
    s3_hd_fill_rect(&c, 0, 0, CARD_DIRTY_W, CARD_DIRTY_H, COL_BG);
    qh_card(&c, x, y, CARD_W, CARD_H, CARD_R, true, true);
    qh_icon_box(&c, x + 14, y + 26, 30, 9, false);
    s3_hd_fill_round_rect(&c, x + 14, y + 78, 132, 26, 13, QH_CTA_BG);
    qh_stroke_round(&c, x + 14, y + 78, 132, 26, 13, QH_BLUE, 46);
    qh_stroke_round(&c, x + 15, y + 79, 130, 24, 12, QH_WHITE, 130);
}

static void build_page_bg(ui_qh_page_t page, int rows)
{
    s3_hd_canvas_t saved_c = s_c;
    if (!s3_hd_canvas_init(&s_c, s_bg, SCR_W, SCR_H, SCR_W)) {
        s_c = saved_c;
        return;
    }
    s3_hd_fill_rect(&s_c, 0, 0, SCR_W, SCR_H, QH_BG);
    ui_qh_pages_render_bg(&s_c, page, rows, 0);
    s_c = saved_c;
}

static void ensure_bg(void)
{
    if (!s_card_bg_ready) {
        build_card_bg();
        s_card_bg_ready = true;
    }
    if (s_view == UI_QH_PAGE_HOME) {
        if (s_bg_page != UI_QH_PAGE_HOME) {
            build_home_bg();
            s_bg_page = UI_QH_PAGE_HOME;
            s_bg_rows = 0;
        }
        return;
    }
    /* 米家列表瓷卡高度随在线设备数变化，只在行数变化时重建静态层。 */
    int rows = (s_view == UI_QH_PAGE_MIJIA) ? device_online_count() : 0;
    if (s_bg_page != s_view || s_bg_rows != rows) {
        build_page_bg(s_view, rows);
        s_bg_page = s_view;
        s_bg_rows = rows;
    }
}

static void blit_home_bg_region(int x, int y, int w, int h)
{
    clamp_rect(&x, &y, &w, &h);
    if (w <= 0 || h <= 0) {
        return;
    }
    for (int yy = y; yy < y + h; yy++) {
        memcpy(s_fb + (size_t)yy * SCR_W + x,
               s_bg + (size_t)yy * SCR_W + x,
               (size_t)w * sizeof(uint16_t));
    }
}

/* 页面入场/退场位移 xoff 时从静态背景按列平移拷贝，越界列补白瓷底。 */
static void blit_page_bg_region(int x, int y, int w, int h, int xoff)
{
    clamp_rect(&x, &y, &w, &h);
    if (w <= 0 || h <= 0) {
        return;
    }
    int valid0 = xoff;
    int valid1 = xoff + SCR_W;
    int c0 = x < valid0 ? valid0 : x;
    int c1 = x + w > valid1 ? valid1 : x + w;
    for (int yy = y; yy < y + h; yy++) {
        uint16_t *dst = s_fb + (size_t)yy * SCR_W;
        for (int xx = x; xx < (c0 < x + w ? c0 : x + w); xx++) {
            dst[xx] = COL_BG;
        }
        if (c1 > c0) {
            memcpy(dst + c0,
                   s_bg + (size_t)yy * SCR_W + (c0 - xoff),
                   (size_t)(c1 - c0) * sizeof(uint16_t));
        }
        for (int xx = (c1 > c0 ? c1 : x); xx < x + w; xx++) {
            dst[xx] = COL_BG;
        }
    }
}

static void blit_card_tile(int card_x, int cx0, int cy0, int cx1, int cy1)
{
    int ox = card_x - 2;
    int oy = CARD_Y - 2;
    int sx0 = ox > cx0 ? ox : cx0;
    int sx1 = ox + CARD_DIRTY_W < cx1 ? ox + CARD_DIRTY_W : cx1;
    int sy0 = oy > cy0 ? oy : cy0;
    int sy1 = oy + CARD_DIRTY_H < cy1 ? oy + CARD_DIRTY_H : cy1;
    if (sx0 >= sx1 || sy0 >= sy1) {
        return;
    }
    for (int yy = sy0; yy < sy1; yy++) {
        const uint16_t *src = s_card_bg +
                              (size_t)(yy - oy) * CARD_DIRTY_W + (sx0 - ox);
        uint16_t *dst = s_fb + (size_t)yy * SCR_W + sx0;
        int n = sx1 - sx0;
        for (int i = 0; i < n; i++) {
            uint16_t v = src[i];
            /* 透明像素（= 主页底色）跳过，滑动时两张卡相邻不会互相盖底色。 */
            if (v != COL_BG) {
                dst[i] = v;
            }
        }
    }
}

static void blit_home_cards_region(int x, int y, int w, int h)
{
    int x1 = x + w;
    int y1 = y + h;
    if (s_card_dx == 0) {
        blit_card_tile(CARD_X, x, y, x1, y1);
        return;
    }
    blit_card_tile(CARD_X + s_card_dx, x, y, x1, y1);
    if (s_card_dx < 0) {
        if (s_card + 1 < CARD_COUNT) {
            blit_card_tile(CARD_X + s_card_dx + CARD_W, x, y, x1, y1);
        }
    } else if (s_card - 1 >= 0) {
        blit_card_tile(CARD_X + s_card_dx - CARD_W, x, y, x1, y1);
    }
}

static void compose_home_region(int x, int y, int w, int h, bool with_detail)
{
    ensure_bg();
    clamp_rect(&x, &y, &w, &h);
    if (w <= 0 || h <= 0) {
        return;
    }
    blit_home_bg_region(x, y, w, h);
    blit_home_cards_region(x, y, w, h);

    s3_hd_canvas_set_clip(&s_c, x, y, w, h);
    s_layer = LAYER_DYNAMIC;
    uint32_t now = lv_tick_get();
    draw_hero(now);
    draw_cards();
    draw_status(now);
    s_layer = LAYER_FULL;
    s3_hd_canvas_clear_clip(&s_c);
    if (with_detail && s_detail_open) {
        draw_detail();
    }
}

static void compose_page_region(int x, int y, int w, int h)
{
    ensure_bg();
    clamp_rect(&x, &y, &w, &h);
    if (w <= 0 || h <= 0) {
        return;
    }
    blit_page_bg_region(x, y, w, h, s_page_shift);
    s3_hd_canvas_set_clip(&s_c, x, y, w, h);
    ui_qh_state_t st;
    build_page_state(&st);
    ui_qh_pages_render_fg(&s_c, s_view, &st, s_page_shift);
    s3_hd_canvas_clear_clip(&s_c);
    s_layer = LAYER_FULL;
}

/* LVGL 以 LV_COLOR_16_SWAP=y 编译，帧缓冲里的 RGB565 必须按面板字节序
 * 存放（标准 0xF800 → 内存 F8 00）。P0 的混合数学用标准值，因此在每次
 * 合成结束后统一交换本区域，避免每个绘制原语各写一套字节序。 */
static void swap_region(int x, int y, int w, int h)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > SCR_W) w = SCR_W - x;
    if (y + h > SCR_H) h = SCR_H - y;
    if (w <= 0 || h <= 0) {
        return;
    }
    for (int yy = y; yy < y + h; yy++) {
        uint16_t *row = s_fb + (size_t)yy * SCR_W;
        for (int xx = x; xx < x + w; xx++) {
            uint16_t v = row[xx];
            row[xx] = (uint16_t)((v >> 8) | (v << 8));
        }
    }
}

static void redraw_all(void)
{
    if (!s_ready) {
        return;
    }
    if (s_view == UI_QH_PAGE_HOME) {
        compose_home_region(0, 0, SCR_W, SCR_H, true);
    } else {
        compose_page_region(0, 0, SCR_W, SCR_H);
    }
    swap_region(0, 0, SCR_W, SCR_H);
    invalidate_area(0, 0, SCR_W, SCR_H);
    s_tick_drew = true;
}

static void redraw_region(int x, int y, int w, int h)
{
    if (!s_ready) {
        return;
    }
    if (s_detail_open) {
        redraw_all();
        return;
    }
    if (s_view == UI_QH_PAGE_HOME) {
        compose_home_region(x, y, w, h, false);
    } else {
        compose_page_region(x, y, w, h);
    }
    swap_region(x, y, w, h);
    invalidate_area(x, y, w, h);
    s_tick_drew = true;
}

/* ------------------------------- 页面导航 ------------------------------- */

static void page_anim_exec(void *var, int32_t value)
{
    (void)var;
    s_page_shift = (int)value;
    redraw_all();
}

static void page_enter_done(lv_anim_t *a)
{
    (void)a;
    s_page_shift = 0;
    s_page_anim = false;
    redraw_all();
}

static void page_leave_done(lv_anim_t *a)
{
    (void)a;
    s_view = UI_QH_PAGE_HOME;
    s_page_shift = 0;
    s_page_anim = false;
    redraw_all();
}

static void page_enter(ui_qh_page_t page)
{
    if (s_page_anim || page <= UI_QH_PAGE_HOME || page >= UI_QH_PAGE_COUNT) {
        return;
    }
    s_view = page;
    s_detail_open = false;
    s_page_anim = true;
    s_page_shift = 12;
    lv_anim_del(&s_page_anim_tag, page_anim_exec);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, &s_page_anim_tag);
    lv_anim_set_values(&a, 12, 0);
    lv_anim_set_time(&a, 180);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, page_anim_exec);
    lv_anim_set_ready_cb(&a, page_enter_done);
    lv_anim_start(&a);
    redraw_all();
}

static void page_leave(void)
{
    if (s_page_anim || s_view == UI_QH_PAGE_HOME) {
        return;
    }
    s_page_anim = true;
    lv_anim_del(&s_page_anim_tag, page_anim_exec);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, &s_page_anim_tag);
    lv_anim_set_values(&a, 0, 12);
    lv_anim_set_time(&a, 160);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, page_anim_exec);
    lv_anim_set_ready_cb(&a, page_leave_done);
    lv_anim_start(&a);
}

static uint32_t slider_now(void) { return lv_tick_get(); }

static void quick_brightness_changed(int value, bool force)
{
    if (value < 10) value = 10;
    if (value > 100) value = 100;
    if (value == s_brightness && !force) return;
    s_brightness = value;
    uint32_t now = slider_now();
    if (force || s_slider_post_val < 0 || abs(value - s_slider_post_val) >= 2 ||
        tick_elapsed(now, s_slider_post_ms) >= 80) {
        s_slider_post_ms = now;
        s_slider_post_val = value;
        intent_post(INTENT_BRIGHTNESS_SET, value);
    }
    if (s_view == UI_QH_PAGE_QUICK) {
        redraw_region(8, 64, 304, 96);
    } else if (s_view == UI_QH_PAGE_HOME) {
        s_card_dirty[2] = true;
    }
}

static void quick_volume_changed(int value, bool force)
{
    if (value < 0) value = 0;
    if (value > 100) value = 100;
    if (value == s_volume && !force) return;
    s_volume = value;
    uint32_t now = slider_now();
    if (force || s_slider_post_val < 0 || abs(value - s_slider_post_val) >= 2 ||
        tick_elapsed(now, s_slider_post_ms) >= 80) {
        s_slider_post_ms = now;
        s_slider_post_val = value;
        intent_post(INTENT_VOL_SET, value);
    }
    if (s_view == UI_QH_PAGE_QUICK) {
        redraw_region(8, 168, 304, 64);
    } else if (s_view == UI_QH_PAGE_MUSIC) {
        redraw_region(8, 192, 304, 40);
    } else if (s_view == UI_QH_PAGE_HOME) {
        s_card_dirty[2] = true;
    }
}

/* ------------------------------- 交互动作 ------------------------------- */

static void set_bubble_ms(const char *text, uint32_t hold_ms)
{
    if (text == NULL) {
        return;
    }
    copy_str(s_bubble, sizeof(s_bubble), text);
    s_bubble_on = true;
    if (hold_ms < 300) hold_ms = 300;
    s_bubble_until = lv_tick_get() + hold_ms;
    redraw_region(PET_DIRTY_X, PET_DIRTY_Y, PET_DIRTY_W, PET_DIRTY_H);
}

static void set_bubble(const char *text)
{
    set_bubble_ms(text, 1300);
}

static void set_card_now(int idx)
{
    if (idx < 0) idx = 0;
    if (idx >= CARD_COUNT) idx = CARD_COUNT - 1;
    if (idx == s_card && s_card_dx == 0) {
        return;
    }
    s_card = idx;
    s_card_dx = 0;
    s_card_anim_dir = 0;
    s_card_dirty[idx] = false;
    redraw_region(CARD_DIRTY_X, CARD_DIRTY_Y, CARD_DIRTY_W, CARD_DIRTY_H);
}

static void card_anim_exec(void *var, int32_t value)
{
    (void)var;
    s_card_dx = (int)value;
    redraw_region(CARD_DIRTY_X, CARD_DIRTY_Y, CARD_DIRTY_W, CARD_DIRTY_H);
}

static void card_anim_ready(lv_anim_t *a)
{
    (void)a;
    int dir = s_card_anim_dir;
    if (dir > 0) {
        s_card++;
    } else if (dir < 0) {
        s_card--;
    }
    if (s_card < 0) s_card = 0;
    if (s_card >= CARD_COUNT) s_card = CARD_COUNT - 1;
    s_card_dx = 0;
    s_card_anim_dir = 0;
    s_pet_glance_until = lv_tick_get() + 220;
    s_pet_glance_dir = (dir >= 0) ? 1 : -1;
    s_card_dirty[s_card] = false;
    redraw_region(CARD_DIRTY_X, CARD_DIRTY_Y, CARD_DIRTY_W, CARD_DIRTY_H);
    redraw_region(PET_DIRTY_X, PET_DIRTY_Y + 40, PET_DIRTY_W, PET_DIRTY_H - 40);
}

static void start_card_anim(int dir)
{
    lv_anim_del(&s_card_anim_tag, card_anim_exec);
    s_card_anim_dir = dir;
    int target = dir > 0 ? -CARD_W : (dir < 0 ? CARD_W : 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, &s_card_anim_tag);
    lv_anim_set_values(&a, s_card_dx, target);
    lv_anim_set_time(&a, 180);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, card_anim_exec);
    lv_anim_set_ready_cb(&a, card_anim_ready);
    lv_anim_start(&a);
}

static void open_detail(void)
{
    if (s_detail_open) {
        return;
    }
    s_detail_open = true;
    s_detail_y = SCR_H;
    redraw_all();
}

static void close_detail(void)
{
    if (!s_detail_open) {
        return;
    }
    s_detail_open = false;
    redraw_all();
}

static bool point_in_rect(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static void handle_hero_tap(uint32_t now, int x, int y)
{
    s_pet_press_until = now + 140;
    redraw_region(PET_DIRTY_X, PET_DIRTY_Y, PET_DIRTY_W, PET_DIRTY_H);

    if (tick_elapsed(now, s_last_tap_ms) < 320 &&
        abs(x - s_last_tap.x) < 28 && abs(y - s_last_tap.y) < 28) {
        s_pending_single = false;
        s_force_jump_until = now + 5 * 83 + 40;
        s_stat_target[0] += 2;
        if (s_stat_target[0] > 100) s_stat_target[0] = 100;
        set_bubble("好开心");
        s_last_tap_ms = 0;
    } else {
        s_last_tap_ms = now;
        s_last_tap.x = (lv_coord_t)x;
        s_last_tap.y = (lv_coord_t)y;
        s_pending_single = true;
        s_pending_single_until = now + 280;
    }
}

static void handle_tap(int x, int y)
{
    uint32_t now = lv_tick_get();
    if (point_in_rect(x, y, HERO_X, HERO_Y, HERO_W, HERO_H)) {
        handle_hero_tap(now, x, y);
        return;
    }
    if (point_in_rect(x, y, CARD_X, CARD_Y, CARD_W, CARD_H)) {
        if (s_card == 0) {
            intent_post(INTENT_PTT, 0);
        } else {
            page_enter((ui_qh_page_t)s_card);
        }
        return;
    }
    if (point_in_rect(x, y, STAT_X, STAT_Y, STAT_W, STAT_H)) {
        open_detail();
    }
}

static void toggle_mijia_row(int row)
{
    ui_qh_state_t st;
    build_page_state(&st);
    if (row < 0 || row >= st.rows) return;
    const ui_qh_device_t *d = &st.dev[row];

    if (!s_online) {
        ui_post_evt(UI_EVT_TOAST, 0, "网络离线");
        return;
    }
    if (st.stale) {
        ui_post_evt(UI_EVT_TOAST, 0, "状态已过期 · 只读");
        return;
    }
    if (s_home.health.mqtt != HOME_SERVICE_ONLINE ||
        s_home.health.bridge != HOME_SERVICE_ONLINE) {
        ui_post_evt(UI_EVT_TOAST, 0, "控制服务离线");
        return;
    }
    if (st.cmd_pending) {
        ui_post_evt(UI_EVT_TOAST, 0, "上一指令执行中");
        return;
    }
    if (!d->present || !d->power_known) {
        ui_post_evt(UI_EVT_TOAST, 0, "状态待同步");
        return;
    }
    /* 不做本地乐观翻转：publish 被服务层接受后由 home_model 进入 provisional。 */
    if (!intent_post_device_set(d->slot, !d->power, d->generation)) {
        ui_post_evt(UI_EVT_TOAST, 0, "命令队列忙");
    }
}

static void handle_page_tap(int x, int y)
{
    ui_qh_hit_t hit = ui_qh_pages_hit(s_view, x, y);
    switch (hit.action) {
    case UI_QH_TAP_BACK:
        page_leave();
        break;
    case UI_QH_TAP_MUSIC_PREV:
        if (!s_airplay_active) {
            ui_post_evt(UI_EVT_TOAST, 0, "AirPlay 待连接");
        } else {
            intent_post(INTENT_MUSIC_PREV, 0);
        }
        break;
    case UI_QH_TAP_MUSIC_PLAY:
        if (!s_airplay_active) {
            ui_post_evt(UI_EVT_TOAST, 0, "AirPlay 待连接");
        } else {
            intent_post(INTENT_MUSIC_TOGGLE, 0);
        }
        break;
    case UI_QH_TAP_MUSIC_NEXT:
        if (!s_airplay_active) {
            ui_post_evt(UI_EVT_TOAST, 0, "AirPlay 待连接");
        } else {
            intent_post(INTENT_MUSIC_NEXT, 0);
        }
        break;
    case UI_QH_TAP_AUTO:
        if (!s_auto_available) {
            ui_post_evt(UI_EVT_TOAST, 0, "环境光不可用");
            break;
        }
        s_auto_on = !s_auto_on;
        intent_post(INTENT_AUTO_BRIGHTNESS_SET, s_auto_on ? 1 : 0);
        ui_post_evt(UI_EVT_TOAST, 0, s_auto_on ? "自动亮度 · 已开启" : "自动亮度 · 已关闭");
        redraw_region(8, 8, 304, 48);
        redraw_region(8, 64, 304, 96);
        break;
    case UI_QH_TAP_ROTATE:
        intent_post(INTENT_ROTATE_DISPLAY, 0);
        break;
    case UI_QH_TAP_AUTO_ROTATE:
        s_auto_rotate = !s_auto_rotate;
        intent_post(INTENT_AUTO_ROTATE_SET, s_auto_rotate ? 1 : 0);
        redraw_region(8, 8, 304, 48);
        break;
    case UI_QH_TAP_MIJIA_SWITCH:
        toggle_mijia_row(hit.row);
        break;
    default:
        break;
    }
}

static void touch_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    lv_point_t p = {0, 0};
    if (indev) {
        lv_indev_get_point(indev, &p);
    }

    if (code == LV_EVENT_PRESSED) {
        if (s_detail_open || s_page_anim || s_card_anim_dir != 0) {
            return;
        }
        s_pressed = true;
        s_press = p;
        s_press_ms = lv_tick_get();
        s_long_fired = false;
        s_gesture = 0;
        s_drag_dx = 0;
        s_drag_slider = UI_QH_SLIDER_NONE;
        s_slider_post_val = -1;

        if (s_view != UI_QH_PAGE_HOME) {
            ui_qh_slider_t sl = ui_qh_pages_slider_hit(s_view, p.x, p.y);
            if (sl != UI_QH_SLIDER_NONE) {
                s_drag_slider = sl;
                if (sl == UI_QH_SLIDER_BRIGHTNESS && s_auto_on) {
                    s_auto_on = false;
                    intent_post(INTENT_AUTO_BRIGHTNESS_SET, 0);
                    ui_post_evt(UI_EVT_TOAST, 0, "已切换手动");
                    redraw_region(8, 8, 304, 48);
                }
                int v = ui_qh_pages_slider_value(s_view, sl, p.x);
                if (sl == UI_QH_SLIDER_BRIGHTNESS) quick_brightness_changed(v, true);
                else quick_volume_changed(v, true);
            }
        }
        return;
    }

    if (code == LV_EVENT_PRESSING) {
        if (!s_pressed || s_detail_open || s_long_fired) {
            return;
        }
        if (s_view != UI_QH_PAGE_HOME) {
            if (s_drag_slider != UI_QH_SLIDER_NONE) {
                int v = ui_qh_pages_slider_value(s_view, s_drag_slider, p.x);
                if (s_drag_slider == UI_QH_SLIDER_BRIGHTNESS) {
                    quick_brightness_changed(v, false);
                } else {
                    quick_volume_changed(v, false);
                }
            }
            return;
        }

        int dx = p.x - s_press.x;
        int dy = p.y - s_press.y;
        if (s_gesture == 0) {
            if (abs(dx) > 12 && abs(dx) * 10 > abs(dy) * 12) {
                if (!point_in_rect(s_press.x, s_press.y, CARD_X, CARD_Y, CARD_W, CARD_H)) {
                    s_gesture = 2;
                    return;
                }
                s_gesture = 1;
            } else if (abs(dy) > 12) {
                s_gesture = 2;
                return;
            }
        }
        if (s_gesture == 1) {
            if ((s_card == 0 && dx > 0) || (s_card == CARD_COUNT - 1 && dx < 0)) {
                dx /= 3;
            }
            if (dx > CARD_W) dx = CARD_W;
            if (dx < -CARD_W) dx = -CARD_W;
            if (dx != s_drag_dx) {
                s_drag_dx = dx;
                s_card_dx = dx;
                redraw_region(CARD_DIRTY_X, CARD_DIRTY_Y, CARD_DIRTY_W, CARD_DIRTY_H);
            }
        }
        return;
    }

    if (code == LV_EVENT_RELEASED) {
        if (s_detail_open) {
            if (point_in_rect(p.x, p.y, 196, s_detail_y + 8, 110, 36)) {
                close_detail();
                ota_ui_open();
            } else {
                close_detail();
            }
            return;
        }
        if (!s_pressed) {
            return;
        }
        if (s_view != UI_QH_PAGE_HOME) {
            if (s_drag_slider != UI_QH_SLIDER_NONE) {
                ui_qh_slider_t sl = s_drag_slider;
                int v = ui_qh_pages_slider_value(s_view, sl, p.x);
                if (sl == UI_QH_SLIDER_BRIGHTNESS) quick_brightness_changed(v, true);
                else quick_volume_changed(v, true);
                s_drag_slider = UI_QH_SLIDER_NONE;
                s_pressed = false;
                /* 只刷滑条所在卡片，避免松手时整屏 153KB SPI 重刷。 */
                if (s_view == UI_QH_PAGE_MUSIC) {
                    redraw_region(8, 192, 304, 40);
                } else if (sl == UI_QH_SLIDER_BRIGHTNESS) {
                    redraw_region(8, 64, 304, 96);
                } else {
                    redraw_region(8, 168, 304, 64);
                }
                return;
            }
            int dx = p.x - s_press.x;
            int dy = p.y - s_press.y;
            s_pressed = false;
            if (s_press.x < 20 && dx > 48 && dx > abs(dy) * 3 / 2) {
                page_leave();
                return;
            }
            if (abs(dx) + abs(dy) <= 14) {
                handle_page_tap(p.x, p.y);
            }
            return;
        }

        bool was_long = s_long_fired;
        int gesture = s_gesture;
        int drag = s_drag_dx;
        s_pressed = false;
        s_long_fired = false;
        s_gesture = 0;
        if (was_long) {
            return;
        }
        if (gesture == 1) {
            if (drag <= -40 && s_card + 1 < CARD_COUNT) {
                start_card_anim(1);
            } else if (drag >= 40 && s_card > 0) {
                start_card_anim(-1);
            } else {
                start_card_anim(0);
            }
            return;
        }
        if (gesture == 2) {
            return;
        }
        int moved = abs(p.x - s_press.x) + abs(p.y - s_press.y);
        if (moved > 14) {
            return;
        }
        handle_tap(p.x, p.y);
        return;
    }

    if (code == LV_EVENT_PRESS_LOST || code == LV_EVENT_CANCEL) {
        if (s_card_dx != 0 && s_card_anim_dir == 0) {
            start_card_anim(0);
        }
        s_pressed = false;
        s_long_fired = false;
        s_gesture = 0;
        s_drag_slider = UI_QH_SLIDER_NONE;
    }
}

/* --------------------------------- 心跳 --------------------------------- */

static pet_group_t desired_group(uint32_t now)
{
    /* §7.2 优先级：ALERT failed > 本次失败 failed > LISTENING/THINKING/SPEAKING >
     * happy jumping > 服务端心情覆盖组 > 离线 idle+压暗 > idle。 */
    if (s_state == UI_STATE_ALERT) {
        return PET_GROUP_FAILED;
    }
    if (s_pet_fail_until && tick_elapsed(now, s_pet_fail_until) < 0) {
        return PET_GROUP_FAILED;
    }
    switch (s_state) {
    case UI_STATE_LISTENING: return PET_GROUP_WAITING;
    case UI_STATE_THINKING:  return PET_GROUP_RUNNING;
    case UI_STATE_SPEAKING:  return PET_GROUP_WAVING;
    default: break;
    }
    if (s_force_jump_until && tick_elapsed(now, s_force_jump_until) < 0) {
        return PET_GROUP_JUMPING;
    }
    if (mood_anim_active(now)) {
        return s_mood_group;
    }
    if (!s_online) {
        return PET_GROUP_IDLE;
    }
    return PET_GROUP_IDLE;
}

static void clock_refresh(uint32_t now, bool *dirty)
{
    bool valid = ui_theme_clock_is_real();
    int minute = -1;
    char hm[8] = "--:--";
    if (valid) {
        time_t t = time(NULL);
        struct tm tm;
        if (t >= 1600000000L && localtime_r(&t, &tm) != NULL) {
            minute = tm.tm_hour * 60 + tm.tm_min;
            snprintf(hm, sizeof(hm), "%02d:%02d", tm.tm_hour, tm.tm_min);
        } else {
            valid = false;
        }
    }
    if (valid != s_clock_valid || minute != s_clock_min ||
        strcmp(hm, s_clock_hm) != 0) {
        s_clock_valid = valid;
        s_clock_min = minute;
        memcpy(s_clock_hm, hm, sizeof(s_clock_hm));
        *dirty = true;
    }
    s_clock_check_ms = now;
}

static bool progress_refresh(uint32_t now)
{
    if (!s_airplay_active || !s_music_playing || s_music_dur <= 0 || s_display_off) {
        s_music_tick_ms = now;
        return false;
    }
    int32_t elapsed = tick_elapsed(now, s_music_tick_ms);
    if (elapsed < 1000) return false;
    int add = elapsed / 1000;
    s_music_tick_ms += (uint32_t)add * 1000u;
    s_music_pos += add;
    if (s_music_pos >= s_music_dur) {
        s_music_pos = s_music_dur;
        s_music_playing = false;   /* 到末尾冻结，等组件下一次 PROGRESS/PLAYING */
    }
    s_card_dirty[1] = true;
    return true;
}

static void refresh_ambient(uint32_t now)
{
    if (tick_elapsed(now, s_ambient_check_ms) < 1000) return;
    s_ambient_check_ms = now;

    auto_als_diag_t diag;
    auto_als_get_diag(&diag);
    bool env_ok = s_home_valid &&
                  (s_home.environment.valid_mask & HOME_ENV_LIGHT) &&
                  !env_is_stale();
    bool als_ok = !diag.disabled &&
                  (diag.samples_ok > 0 || diag.state != AUTO_ALS_SUSPENDED);

    char buf[32];
    if (env_ok) {
        snprintf(buf, sizeof(buf), "环境光 %.0f lx", (double)s_home.environment.light);
    } else if (als_ok && diag.samples_ok > 0) {
        snprintf(buf, sizeof(buf), "环境光 自动采样");
    } else if (als_ok) {
        snprintf(buf, sizeof(buf), "环境光采样中");
    } else {
        snprintf(buf, sizeof(buf), "环境光不可用");
    }

    bool changed = strcmp(buf, s_ambient) != 0 ||
                   s_auto_available != als_ok;
    copy_str(s_ambient, sizeof(s_ambient), buf);
    s_auto_available = als_ok;   /* 自动亮度只能由 ALS 目标驱动，环境光仅参考显示 */
    if (changed) {
        if (s_view == UI_QH_PAGE_QUICK) {
            redraw_region(8, 8, 304, 48);
            redraw_region(8, 64, 304, 96);
        }
    }
}

static void tick_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_ready || s_display_off) {
        return;
    }
    /* OTA 面板在顶层常驻刷新：冻结底层自绘帧缓冲，避免全屏脏区抢刷新
     * 带宽导致面板闪动/掉帧；关闭面板后下一 tick 自动恢复。 */
    if (ota_ui_is_open()) {
        return;
    }
    uint32_t now = lv_tick_get();

    if (tick_elapsed(now, s_clock_check_ms) >= 1000) {
        bool clock_dirty = false;
        clock_refresh(now, &clock_dirty);
        if (clock_dirty) s_card_dirty[0] = true;
    }
    bool progress_dirty = progress_refresh(now);

    if (s_view != UI_QH_PAGE_HOME) {
        refresh_ambient(now);
        if (!s_page_anim) {
            if (s_view == UI_QH_PAGE_MUSIC && progress_dirty) {
                redraw_region(136, 64, 176, 120);
            } else if (s_view == UI_QH_PAGE_MIJIA &&
                       tick_elapsed(now, s_summary_check_ms) >= 1000) {
                s_summary_check_ms = now;
                redraw_region(8, 64, 304, 20);
            }
        }
        if (s_tick_drew) {
            s_perf_frames++;
            s_tick_drew = false;
        }
        if (tick_elapsed(now, s_perf_t0) >= 5000) {
            uint32_t elapsed = now - s_perf_t0;
            ESP_LOGI("perf", "hd_fps_5s=%u", (unsigned)(s_perf_frames * 1000u / elapsed));
            s_perf_frames = 0;
            s_perf_t0 = now;
        }
        return;
    }
    refresh_ambient(now);

    if (s_detail_open) {
        if (s_detail_y > DETAIL_Y) {
            s_detail_y -= 28;
            if (s_detail_y < DETAIL_Y) {
                s_detail_y = DETAIL_Y;
            }
            redraw_all();
        }
        return;
    }

    if (s_pressed && !s_long_fired && s_gesture == 0 &&
        point_in_rect(s_press.x, s_press.y, HERO_X, HERO_Y, HERO_W, HERO_H) &&
        tick_elapsed(now, s_press_ms) >= 600) {
        s_long_fired = true;
        s_pending_single = false;
        intent_post(INTENT_PTT, 0);
        set_bubble("正在聆听…");
    }

    if (s_pending_single && tick_elapsed(now, s_pending_single_until) >= 0) {
        s_pending_single = false;
        s_stat_target[0] += 1;
        if (s_stat_target[0] > 100) s_stat_target[0] = 100;
        set_bubble("摸摸头");
    }

    bool pet_dirty = false;
    bool mood_active = mood_anim_active(now);
    if (mood_active != s_mood_active_last) {
        s_mood_active_last = mood_active;
        pet_dirty = true;
    }
    pet_group_t group = desired_group(now);
    if (group != s_pet_group) {
        s_pet_group = group;
        s_pet_frame = 0;
        s_pet_frame_ms = now;
        pet_dirty = true;
    }
    if (!ota_manager_is_quiescing()) {
        int count;
        int interval;
        (void)pet_group_frames(s_pet_group, &count, &interval);
        if (mood_active && s_mood_interval_ms > 0) {
            interval = s_mood_interval_ms;
        }
        if (s_pet_frame >= count) {
            s_pet_frame = count - 1;
        }
        if (tick_elapsed(now, s_pet_frame_ms) >= interval) {
            if (s_pet_frame + 1 < count) {
                s_pet_frame++;
            } else if (s_pet_group != PET_GROUP_JUMPING ||
                       (mood_active && s_mood_group == PET_GROUP_JUMPING)) {
                s_pet_frame = 0;
            }
            s_pet_frame_ms = now;
            pet_dirty = true;
        }
    }

    int pm = pet_total_pm(now);
    if (pm != s_pet_last_pm) {
        s_pet_last_pm = pm;
        pet_dirty = true;
    }
    if (s_pet_group == PET_GROUP_WAITING ||
        s_state == UI_STATE_LISTENING || s_state == UI_STATE_THINKING ||
        s_state == UI_STATE_SPEAKING) {
        pet_dirty = true; /* 聆听环随 tick 变化 */
    }
    if (tick_elapsed(now, s_pet_glance_until) < 0) {
        pet_dirty = true;
    }
    if (pet_dirty) {
        redraw_region(PET_DIRTY_X, PET_DIRTY_Y, PET_DIRTY_W, PET_DIRTY_H);
    }

    bool stat_dirty = false;
    for (int i = 0; i < 3; i++) {
        int32_t target = s_stat_target[i] * 10;
        if (s_stat_disp[i] != target) {
            int32_t delta = target - s_stat_disp[i];
            int32_t step = delta / 4;
            if (step == 0) {
                step = delta > 0 ? 1 : -1;
            }
            s_stat_disp[i] += step;
            if ((delta > 0 && s_stat_disp[i] > target) ||
                (delta < 0 && s_stat_disp[i] < target)) {
                s_stat_disp[i] = target;
            }
            stat_dirty = true;
        }
    }
    if (stat_dirty) {
        redraw_region(STAT_DIRTY_X, STAT_DIRTY_Y, STAT_DIRTY_W, STAT_DIRTY_H);
    }

    if (s_bubble_on && tick_elapsed(now, s_bubble_until) >= 0) {
        s_bubble_on = false;
        redraw_region(PET_DIRTY_X, PET_DIRTY_Y, PET_DIRTY_W, PET_DIRTY_H);
    }

    /* 不可见卡只记 dirty，切到该卡/横滑结束时按最新快照合成一次。 */
    if (s_card_dx == 0) {
        for (int i = 0; i < CARD_COUNT; i++) {
            if (!s_card_dirty[i] || i != s_card) continue;
            s_card_dirty[i] = false;
            redraw_region(CARD_DIRTY_X, CARD_DIRTY_Y, CARD_DIRTY_W, CARD_DIRTY_H);
        }
    }

    /* 首页自己的 5s 窗口帧率：只统计真正产生脏区的 tick，便于串口
     * grep "perf.*hd_fps_5s" 与既有 LVGL fps_5s 对照。 */
    if (s_tick_drew) {
        s_perf_frames++;
        s_tick_drew = false;
    }
    if (tick_elapsed(now, s_perf_t0) >= 5000) {
        uint32_t elapsed = now - s_perf_t0;
        ESP_LOGI("perf", "hd_fps_5s=%u", (unsigned)(s_perf_frames * 1000u / elapsed));
        s_perf_frames = 0;
        s_perf_t0 = now;
    }
}

/* ------------------------------- 外部事件 ------------------------------- */

void ui_hd_home_set_state(ui_state_t state)
{
    if (!s_ready || s_state == state) {
        return;
    }
    s_state = state;
    /* 新 PTT/语音阶段由 router 清理瞬时失败覆盖（§7.2）。 */
    if (state == UI_STATE_LISTENING || state == UI_STATE_THINKING ||
        state == UI_STATE_SPEAKING) {
        s_pet_fail_until = 0;
    }
    if (s_view == UI_QH_PAGE_HOME) {
        redraw_region(HERO_DIRTY_X, HERO_DIRTY_Y, HERO_DIRTY_W, HERO_DIRTY_H);
        redraw_region(STAT_X, STAT_Y, STAT_W, 26);
    }
}

void ui_hd_home_set_online(bool online)
{
    if (!s_ready || s_online == online) {
        return;
    }
    s_online = online;
    redraw_all();
}

void ui_hd_home_set_music_playing(bool playing)
{
    if (!s_ready || s_music_playing == playing) {
        return;
    }
    s_music_playing = playing;
    s_music_tick_ms = lv_tick_get();
    s_card_dirty[1] = true;
    if (s_view == UI_QH_PAGE_MUSIC) {
        redraw_region(8, 8, 304, 48);
        redraw_region(136, 64, 176, 120);
    }
}

void ui_hd_home_set_music_meta(const char *text)
{
    if (!s_ready || text == NULL || !*text) {
        return;
    }
    const char *sep = strstr(text, " - ");
    if (sep) {
        size_t n = (size_t)(sep - text);
        if (n >= sizeof(s_track)) n = sizeof(s_track) - 1;
        memcpy(s_track, text, n);
        s_track[n] = '\0';
        copy_str(s_artist, sizeof(s_artist), sep + 3);
    } else {
        copy_str(s_track, sizeof(s_track), text);
        s_artist[0] = '\0';
    }
    s_card_dirty[1] = true;
    if (s_view == UI_QH_PAGE_MUSIC) {
        redraw_region(136, 64, 176, 120);
    }
}

void ui_hd_home_set_music_progress(int pos_sec, int dur_sec)
{
    if (!s_ready) {
        return;
    }
    s_music_pos = pos_sec > 0 ? pos_sec : 0;
    s_music_dur = dur_sec > 0 ? dur_sec : 0;
    s_music_tick_ms = lv_tick_get();
    if (s_music_dur > 0 && s_music_pos > s_music_dur) {
        s_music_pos = s_music_dur;
    }
    s_card_dirty[1] = true;
    if (s_view == UI_QH_PAGE_MUSIC) {
        redraw_region(136, 64, 176, 120);
    }
}

void ui_hd_home_set_airplay(bool active)
{
    if (!s_ready) {
        return;
    }
    if (!active) {
        s_airplay_active = false;
        s_music_playing = false;
        s_music_pos = 0;
        s_music_dur = 0;
        s_track[0] = '\0';
        s_artist[0] = '\0';
        s_music_tick_ms = lv_tick_get();
    } else {
        s_airplay_active = true;
        s_music_tick_ms = lv_tick_get();
    }
    s_card_dirty[1] = true;
    if (s_view == UI_QH_PAGE_MUSIC) {
        redraw_region(8, 8, 304, 48);
        redraw_region(8, 64, 120, 120);
        redraw_region(136, 64, 176, 120);
    }
}

void ui_hd_home_set_volume(int percent)
{
    if (!s_ready) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (percent == s_volume) return;
    s_volume = percent;
    s_card_dirty[2] = true;
    if (s_view == UI_QH_PAGE_MUSIC) {
        redraw_region(8, 192, 304, 40);
    } else if (s_view == UI_QH_PAGE_QUICK) {
        redraw_region(8, 168, 304, 64);
    }
}

void ui_hd_home_set_brightness(int percent)
{
    if (!s_ready) return;
    if (percent < 10) percent = 10;
    if (percent > 100) percent = 100;
    if (percent == s_brightness) return;
    s_brightness = percent;
    s_card_dirty[2] = true;
    if (s_view == UI_QH_PAGE_QUICK) {
        redraw_region(8, 64, 304, 96);
    }
}

void ui_hd_home_set_auto_brightness(bool on)
{
    if (!s_ready || s_auto_on == on) return;
    s_auto_on = on;
    if (s_view == UI_QH_PAGE_QUICK) {
        redraw_region(8, 8, 304, 48);
        redraw_region(8, 64, 304, 96);
    }
}

void ui_hd_home_set_rotation(int deg)
{
    if (!s_ready || (deg != 0 && deg != 180) || s_rotation == deg) return;
    s_rotation = deg;
    if (s_view == UI_QH_PAGE_QUICK) {
        redraw_region(8, 8, 304, 48);
    }
}

void ui_hd_home_set_auto_rotate(bool on)
{
    if (!s_ready || s_auto_rotate == on) return;
    s_auto_rotate = on;
    if (s_view == UI_QH_PAGE_QUICK) {
        redraw_region(8, 8, 304, 48);
    }
}

void ui_hd_home_set_failed(const char *reason, int duration_ms)
{
    if (!s_ready) return;
    if (duration_ms <= 0) duration_ms = 1200;
    copy_str(s_fail_text, sizeof(s_fail_text),
             (reason && reason[0]) ? reason : "出错了");
    s_pet_fail_until = lv_tick_get() + (uint32_t)duration_ms;
}

static bool env_equal(const home_environment_t *a, const home_environment_t *b)
{
    return a->valid_mask == b->valid_mask && a->smoke == b->smoke &&
           a->partial == b->partial && a->all_zero == b->all_zero &&
           a->temperature == b->temperature && a->humidity == b->humidity &&
           a->light == b->light && a->feels_like == b->feels_like &&
           a->received_ms == b->received_ms &&
           strcmp(a->comfort, b->comfort) == 0;
}

static bool device_equal(const home_device_t *a, const home_device_t *b)
{
    return a->present == b->present && a->power_known == b->power_known &&
           a->power == b->power && a->confirmed_known == b->confirmed_known &&
           a->confirmed_power == b->confirmed_power && a->pending == b->pending &&
           a->awaiting_readback == b->awaiting_readback &&
           a->desired == b->desired && a->generation == b->generation &&
           strcmp(a->name, b->name) == 0 && strcmp(a->type, b->type) == 0;
}

void ui_hd_home_apply_snapshot(const home_snapshot_t *snap)
{
    if (snap == NULL) return;
    bool first = !s_home_valid;
    home_snapshot_t old = s_home;
    s_home = *snap;
    s_home_valid = true;
    if (!s_ready) return;
    /* Y5：建屏时 redraw_all 用的是空快照；首个有效快照必须立即标脏重绘，
     * 否则首页卡片要等下一份快照才刷新。 */
    if (first) {
        for (int i = 0; i < CARD_COUNT; i++) s_card_dirty[i] = true;
        redraw_all();
        return;
    }

    bool card0 = !env_equal(&old.environment, &s_home.environment) ||
                 old.health.butler != s_home.health.butler;
    if (card0) s_card_dirty[0] = true;

    bool card3 = old.health.mqtt != s_home.health.mqtt ||
                 old.health.bridge != s_home.health.bridge ||
                 old.health.bridge_last_seen_ms != s_home.health.bridge_last_seen_ms;
    for (int i = 0; i < HOME_DEVICE_SLOTS && !card3; i++) {
        if (!device_equal(&old.devices[i], &s_home.devices[i])) card3 = true;
    }
    if (card3) {
        s_card_dirty[3] = true;
        if (s_view == UI_QH_PAGE_MIJIA) {
            redraw_all();
        }
    }
}

void ui_hd_home_set_levels(int mic_rms, int output_rms)
{
    s_mic_rms = mic_rms;
    s_output_rms = output_rms;
    (void)s_output_rms;
}

void ui_hd_home_set_emotion(const char *emotion)
{
    if (!s_ready || emotion == NULL || emotion[0] == '\0') {
        return;
    }
    if (s_state != UI_STATE_IDLE) {
        ESP_LOGI(TAG, "state=%d 非 IDLE，情绪动画延后/忽略：%s", (int)s_state, emotion);
        return;
    }
    uint32_t now = lv_tick_get();
    uint32_t hold_ms = 8000;
    char bubble[64];
    snprintf(bubble, sizeof(bubble), "心情：%.40s", emotion);

    if (strstr(emotion, "开心") || strstr(emotion, "happy") ||
        strstr(emotion, "laughing")) {
        s_mood_group = PET_GROUP_JUMPING;
        s_mood_interval_ms = 0;
        s_mood_dim = 0;
    } else if (strstr(emotion, "思考") || strstr(emotion, "thinking")) {
        s_mood_group = PET_GROUP_RUNNING;   /* 复用 waiting 帧组表现思考活动 */
        s_mood_interval_ms = 0;
        s_mood_dim = 0;
    } else if (strstr(emotion, "疲惫") || strstr(emotion, "低落") ||
               strstr(emotion, "sleepy") || strstr(emotion, "sad")) {
        s_mood_group = PET_GROUP_IDLE;
        s_mood_interval_ms = 320;           /* 安静/低活动：慢帧 + 轻压暗 */
        s_mood_dim = 36;
    } else {
        /* 平静 / relaxed / neutral 及未识别标签：常规 idle */
        s_mood_group = PET_GROUP_IDLE;
        s_mood_interval_ms = 0;
        s_mood_dim = 0;
        if (strstr(emotion, "平静") || strstr(emotion, "relaxed") ||
            strstr(emotion, "neutral")) {
            hold_ms = 10000;
        }
    }
    s_mood_until = now + hold_ms;
    s_pet_frame = 0;
    s_pet_frame_ms = now;
    set_bubble_ms(bubble, 4000);
    redraw_region(HERO_DIRTY_X, HERO_DIRTY_Y, HERO_DIRTY_W, HERO_DIRTY_H);
    ESP_LOGI(TAG, "应用服务端心情：%s group=%d hold=%ums", emotion,
             (int)s_mood_group, (unsigned)hold_ms);
}

void ui_hd_home_set_subtitle(const char *text)
{
    if (!s_ready || text == NULL || !*text) {
        return;
    }
    set_bubble(text);
}

void ui_hd_home_set_subtitle_ms(const char *text, uint32_t hold_ms)
{
    if (!s_ready || text == NULL || !*text) {
        return;
    }
    set_bubble_ms(text, hold_ms);
}

void ui_hd_home_set_display_off(bool off)
{
    if (!s_ready || s_display_off == off) return;
    s_display_off = off;
    if (!off) {
        /* 熄屏期间网络/模型继续更新；亮屏只按最新快照全屏校正一次。 */
        s_clock_check_ms = lv_tick_get();
        s_music_tick_ms = lv_tick_get();
        s_pet_frame_ms = lv_tick_get();
        redraw_all();
    }
}

void ui_hd_home_goto_card(int idx)
{
    if (!s_ready) {
        return;
    }
    set_card_now(idx);
}

int ui_hd_home_current_page(void)
{
    return (int)s_view;
}

/* --------------------------------- 建屏 --------------------------------- */

bool ui_hd_home_create(lv_obj_t *parent)
{
    if (s_ready) {
        return true;
    }
    if (parent == NULL) {
        return false;
    }
    s_fb = (uint16_t *)heap_caps_malloc(S3_HD_FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_bg = (uint16_t *)heap_caps_malloc(S3_HD_FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_card_bg = (uint16_t *)heap_caps_malloc(
        (size_t)CARD_DIRTY_W * CARD_DIRTY_H * sizeof(uint16_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_pet_idx = (uint8_t *)heap_caps_malloc(PET_IDX_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_fb == NULL || s_bg == NULL || s_card_bg == NULL || s_pet_idx == NULL) {
        ESP_LOGE(TAG, "PSRAM alloc failed (fb=%p bg=%p card_bg=%p pet=%p)",
                 s_fb, s_bg, s_card_bg, s_pet_idx);
        if (s_fb) heap_caps_free(s_fb);
        if (s_bg) heap_caps_free(s_bg);
        if (s_card_bg) heap_caps_free(s_card_bg);
        if (s_pet_idx) heap_caps_free(s_pet_idx);
        s_fb = NULL;
        s_bg = NULL;
        s_card_bg = NULL;
        s_pet_idx = NULL;
        return false;
    }
    memset(s_fb, 0, S3_HD_FB_BYTES);
    if (!s3_hd_canvas_init(&s_c, s_fb, SCR_W, SCR_H, SCR_W)) {
        heap_caps_free(s_fb);
        heap_caps_free(s_bg);
        heap_caps_free(s_card_bg);
        heap_caps_free(s_pet_idx);
        s_fb = NULL;
        s_bg = NULL;
        s_card_bg = NULL;
        s_pet_idx = NULL;
        return false;
    }

    s_dsc.header.always_zero = 0;
    s_dsc.header.reserved = 0;
    s_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    s_dsc.header.w = SCR_W;
    s_dsc.header.h = SCR_H;
    s_dsc.data_size = S3_HD_FB_BYTES;
    s_dsc.data = (const uint8_t *)s_fb;

    s_ready = true;
    s_view = UI_QH_PAGE_HOME;
    s_page_anim = false;
    s_page_shift = 0;
    s_drag_slider = UI_QH_SLIDER_NONE;
    s_slider_post_val = -1;
    s_card = 1;                /* 设计稿默认落在音乐预览卡 */
    s_card_dx = 0;
    s_pet_frame = 0;
    s_pet_frame_ms = lv_tick_get();
    s_pet_last_pm = -1;
    s_pet_decoded_data = NULL;
    s_pet_decoded_ok = false;
    s_bg_page = UI_QH_PAGE_COUNT;
    s_bg_rows = -1;
    s_card_bg_ready = false;
    s_layer = LAYER_FULL;
    s_perf_t0 = lv_tick_get();
    s_online = false;          /* 等 INTENT_NET_UP；启动时先显示未知/离线 */
    s_airplay_active = false;
    s_music_playing = false;
    s_music_pos = 0;
    s_music_dur = 0;
    s_track[0] = '\0';
    s_artist[0] = '\0';
    s_display_off = false;
    s_pet_fail_until = 0;
    s_brightness = 100;
    s_auto_on = true;
    s_auto_available = true;
    s_auto_rotate = true;
    s_rotation = 0;
    strcpy(s_ambient, "环境光未知");
    s_ambient_check_ms = 0;
    s_summary_check_ms = 0;
    s_clock_check_ms = 0;
    memset(s_card_dirty, 0, sizeof(s_card_dirty));
    s_clock_valid = false;
    s_clock_min = -1;
    strcpy(s_clock_hm, "--:--");
    bool clock_dirty = false;
    clock_refresh(lv_tick_get(), &clock_dirty);
    (void)clock_dirty;
    ui_qh_lvtext_register();
    redraw_all();

    s_img = lv_img_create(parent);
    lv_img_set_src(s_img, &s_dsc);
    lv_obj_set_pos(s_img, 0, 0);
    lv_obj_clear_flag(s_img, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_touch = lv_obj_create(parent);
    lv_obj_set_size(s_touch, SCR_W, SCR_H);
    lv_obj_set_pos(s_touch, 0, 0);
    lv_obj_set_style_bg_opa(s_touch, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_touch, 0, 0);
    lv_obj_set_style_pad_all(s_touch, 0, 0);
    lv_obj_set_style_radius(s_touch, 0, 0);
    lv_obj_clear_flag(s_touch, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_touch, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_touch, touch_cb, LV_EVENT_ALL, NULL);
    lv_obj_move_foreground(s_touch);

    /* 33ms tick 与 LVGL 刷新周期对齐，允许 30fps 脏区更新（原 50ms 上限 20fps）。 */
    s_tick = lv_timer_create(tick_cb, 33, NULL);
    ESP_LOGI(TAG, "Qinghua 4-page ready: fb=%u B bg=%u B card=%u B pet=%u B (PSRAM), 30 fps tick",
             (unsigned)S3_HD_FB_BYTES, (unsigned)S3_HD_FB_BYTES,
             (unsigned)(CARD_DIRTY_W * CARD_DIRTY_H * 2), (unsigned)PET_IDX_BYTES);
    return true;
}

#ifdef UI_HD_HOME_HOST_PREVIEW
/* 仅主机预览/基准使用：暴露 PSRAM 帧缓冲，固件构建不会编译到该符号。 */
uint16_t *ui_hd_home_framebuffer(void)
{
    return s_fb;
}

void ui_hd_home_host_tick(void)
{
    tick_cb(NULL);
}
#endif
