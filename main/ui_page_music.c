#include "ui_page_music.h"

#include <stdlib.h>
#include <string.h>

#include "ui_quick_panel.h"
#include "ui_screensaver.h"
#include "ui_theme.h"

#define COVER_SIZE       168
#define SPECTRUM_COUNT   7
#define SPECTRUM_BAR_W   16
#define SPECTRUM_STEP    36
#define SPECTRUM_BASE_Y  180
#define BG_ANIM_MS       500
#define SPECTRUM_IDLE_MS 80
#define IDLE_WALK_MS     300

static lv_obj_t *s_page;
static lv_obj_t *s_cover_card;
static lv_obj_t *s_cover_old;
static lv_obj_t *s_cover_new;
static lv_obj_t *s_segments[SPECTRUM_COUNT];
static lv_obj_t *s_bars[SPECTRUM_COUNT];
static lv_obj_t *s_play_icon;
static lv_obj_t *s_volume_label;
static lv_obj_t *s_voice_panel;
static lv_obj_t *s_voice_bars[SPECTRUM_COUNT];
static ui_artwork_t *s_art;
static ui_artwork_t *s_retiring_art;
static ui_state_t s_state = UI_STATE_IDLE;
static bool s_playing;
static bool s_airplay;
static int s_mic_rms;
static int s_output_rms;
static int s_bands[4];
static int s_idle_levels[SPECTRUM_COUNT] = { 18, 31, 22, 36, 25, 15, 29 };
static uint32_t s_idle_last_step;
static int s_track_idx;
static int s_volume = 70;
static int s_voice_panel_y = 240;
static bool s_display_off;
static lv_timer_t *s_voice_timer;
static lv_timer_t *s_spectrum_timer;

static const uint32_t s_demo_palettes[5][3] = {
    {0x49352B, 0x101114, 0xE8A47C}, {0x263B4C, 0x101114, 0x7EC8FF},
    {0x3E304C, 0x101114, 0xC4B5FD}, {0x25473D, 0x101114, 0x6EE7A0},
    {0x4B3038, 0x101114, 0xFF9AAE},
};

/* 两个图像缩放动画上下文，避免覆盖图片适配 zoom。 */
typedef struct {
    lv_obj_t *img;
    int base_zoom;
} cover_zoom_ctx_t;
static cover_zoom_ctx_t s_old_zoom;
static cover_zoom_ctx_t s_new_zoom;

static struct {
    uint32_t from[2];
    uint32_t to[2];
    uint32_t last_frame_tick;
} s_bg_anim;

static int clamp100(int value)
{
    if (value < 0) return 0;
    return value > 100 ? 100 : value;
}

static void opa_exec(void *var, int32_t value)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

static void art_free(ui_artwork_t *art)
{
    if (art == NULL) return;
    free((void *)art->img.data);
    free(art);
}

void ui_page_music_release_artwork(void *artwork)
{
    art_free((ui_artwork_t *)artwork);
}

static int art_base_zoom(const ui_artwork_t *art)
{
    if (art == NULL || art->img.header.w == 0 || art->img.header.h == 0) return 256;
    int maxdim = art->img.header.w > art->img.header.h ? art->img.header.w : art->img.header.h;
    int zoom = COVER_SIZE * 256 / maxdim;
    if (zoom > 768) zoom = 768;    /* 小图最多 3 倍，避免明显马赛克 */
    return zoom;
}

static void cover_zoom_exec(void *var, int32_t value)
{
    cover_zoom_ctx_t *ctx = (cover_zoom_ctx_t *)var;
    lv_img_set_zoom(ctx->img, (uint16_t)(ctx->base_zoom * value / 256));
}

static void card_zoom_exec(void *var, int32_t value)
{
    lv_obj_set_style_transform_zoom((lv_obj_t *)var, (lv_coord_t)value, 0);
}

static void cover_transition_finish(void)
{
    lv_obj_add_flag(s_cover_old, LV_OBJ_FLAG_HIDDEN);
    art_free(s_retiring_art);
    s_retiring_art = NULL;
}

static void cover_new_settle_ready(lv_anim_t *a)
{
    (void)a;
    cover_transition_finish();
}

static void cover_new_overshoot_ready(lv_anim_t *a)
{
    (void)a;
    /* 104%→100% 只用 60ms，总时长 240ms，过冲严格限制在 4%。 */
    lv_anim_t settle;
    lv_anim_init(&settle);
    lv_anim_set_var(&settle, &s_new_zoom);
    lv_anim_set_values(&settle, 266, 256);
    lv_anim_set_time(&settle, 60);
    lv_anim_set_exec_cb(&settle, cover_zoom_exec);
    lv_anim_set_path_cb(&settle, lv_anim_path_ease_out);
    lv_anim_set_ready_cb(&settle, cover_new_settle_ready);
    lv_anim_start(&settle);
}

static uint32_t palette_mix(uint32_t from, uint32_t to, int value, int duration)
{
    uint32_t out = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        int a = (from >> shift) & 0xFF;
        int b = (to >> shift) & 0xFF;
        int c = a + (b - a) * value / duration;
        out |= (uint32_t)c << shift;
    }
    return out;
}

static void bg_anim_exec(void *var, int32_t value)
{
    (void)var;
    uint32_t now = lv_tick_get();
    if (value < BG_ANIM_MS && s_bg_anim.last_frame_tick != 0 &&
        lv_tick_elaps(s_bg_anim.last_frame_tick) < 66) {
        return;                         /* 全页渐变最多约 15fps，末帧必须落地 */
    }
    s_bg_anim.last_frame_tick = now;
    uint32_t top = palette_mix(s_bg_anim.from[0], s_bg_anim.to[0], value, BG_ANIM_MS);
    uint32_t bottom = palette_mix(s_bg_anim.from[1], s_bg_anim.to[1], value, BG_ANIM_MS);
    lv_obj_set_style_bg_color(s_page, lv_color_hex(top), 0);
    lv_obj_set_style_bg_grad_color(s_page, lv_color_hex(bottom), 0);
}

static void background_to_palette(const uint32_t palette[3])
{
    uint32_t top = palette ? palette[0] : 0x15171C;
    uint32_t bottom = palette ? palette[1] : 0x0B0C0E;
    s_bg_anim.from[0] = lv_color_to32(lv_obj_get_style_bg_color(s_page, 0));
    s_bg_anim.from[1] = lv_color_to32(lv_obj_get_style_bg_grad_color(s_page, 0));
    s_bg_anim.to[0] = top;
    s_bg_anim.to[1] = bottom;
    s_bg_anim.last_frame_tick = 0;
    lv_anim_del(s_page, bg_anim_exec);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_page);
    lv_anim_set_values(&a, 0, BG_ANIM_MS);
    lv_anim_set_time(&a, BG_ANIM_MS);
    lv_anim_set_exec_cb(&a, bg_anim_exec);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_start(&a);
}

static bool music_page_visible(void)
{
    if (s_display_off || s_page == NULL) return false;
    const lv_obj_t *obj = s_page;
    while (obj) {
        if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) return false;
        obj = lv_obj_get_parent(obj);
    }

    lv_area_t coords;
    lv_obj_get_coords(s_page, &coords);
    if (coords.x2 < 0 || coords.y2 < 0 || coords.x1 >= 320 || coords.y1 >= 240) {
        return false;
    }

    /* 屏保和告警是全屏覆盖层，被遮住时只保留最新的 PCM 数据。 */
    lv_obj_t *top = lv_layer_top();
    for (int i = (int)lv_obj_get_child_cnt(top) - 1; i >= 0; i--) {
        lv_obj_t *overlay = lv_obj_get_child(top, i);
        if (lv_obj_has_flag(overlay, LV_OBJ_FLAG_HIDDEN)) continue;
        lv_obj_get_coords(overlay, &coords);
        if (coords.x1 <= 0 && coords.y1 <= 0 && coords.x2 >= 319 && coords.y2 >= 239) {
            return false;
        }
    }
    return true;
}

void ui_page_music_sync_visibility(void)
{
    if (s_voice_timer == NULL || s_spectrum_timer == NULL) return;
    bool visible = music_page_visible();
    bool voice = s_state == UI_STATE_LISTENING || s_state == UI_STATE_THINKING ||
                 s_state == UI_STATE_SPEAKING;

    /* 不可见时连定时器本身也停下，不能只在回调里提前返回。 */
    if (visible && voice) lv_timer_resume(s_voice_timer);
    else lv_timer_pause(s_voice_timer);
    if (visible && s_art == NULL) lv_timer_resume(s_spectrum_timer);
    else lv_timer_pause(s_spectrum_timer);
}

static void spectrum_refresh(void)
{
    static const int band_for_bar[SPECTRUM_COUNT] = { 0, 0, 1, 2, 2, 3, 3 };
    uint32_t accent = s_art ? s_art->palette[2] : 0x7EC8FF;
    bool pcm_active = s_playing && (s_bands[0] || s_bands[1] || s_bands[2] || s_bands[3]);
    uint32_t now_ms = lv_tick_get();
    if (!pcm_active && lv_tick_elaps(s_idle_last_step) >= IDLE_WALK_MS) {
        s_idle_last_step = now_ms;
        for (int i = 0; i < SPECTRUM_COUNT; i++) {
            /* 每 300ms 独立随机游走 ±10%，不做镜像，也不制造对称假山。 */
            s_idle_levels[i] += rand() % 21 - 10;
            if (s_idle_levels[i] < 4) s_idle_levels[i] = 4;
            if (s_idle_levels[i] > 36) s_idle_levels[i] = 36;
        }
    }
    for (int i = 0; i < SPECTRUM_COUNT; i++) {
        int level = pcm_active ? s_bands[band_for_bar[i]] : 0;
        lv_obj_set_style_line_width(s_segments[i], 2 + level / 25, 0);
        lv_obj_set_style_line_opa(s_segments[i], 60 + level * 195 / 100, 0);
        lv_obj_set_style_line_color(s_segments[i], lv_color_hex(accent), 0);
        int h;
        if (pcm_active) {
            h = 24 + level * 96 / 100;
        } else {
            h = 12 + s_idle_levels[i] * 24 / 36;
        }
        lv_obj_set_height(s_bars[i], h);
        lv_obj_set_y(s_bars[i], SPECTRUM_BASE_Y - h);
        lv_obj_set_style_bg_opa(s_bars[i], pcm_active ? 170 + level * 85 / 100 :
                                170 + s_idle_levels[i] * 60 / 36, 0);
    }
}

static void spectrum_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (s_art || !music_page_visible()) {
        ui_page_music_sync_visibility();
        return;
    }
    spectrum_refresh();
}

static void artwork_visibility(void)
{
    bool has_art = s_art != NULL;
    if (has_art) lv_obj_clear_flag(s_cover_card, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < SPECTRUM_COUNT; i++) {
        if (has_art) {
            lv_obj_clear_flag(s_segments[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_bars[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_segments[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_bars[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void ui_page_music_set_artwork(void *artwork)
{
    ui_artwork_t *new_art = (ui_artwork_t *)artwork;
    /* 快速连换封面：先回收上一轮退休图，再让当前图进入本轮淡出。 */
    cover_transition_finish();
    lv_anim_del(&s_old_zoom, cover_zoom_exec);
    lv_anim_del(&s_new_zoom, cover_zoom_exec);
    lv_anim_del(s_cover_old, opa_exec);
    lv_anim_del(s_cover_new, opa_exec);

    s_retiring_art = s_art;
    s_art = new_art;
    artwork_visibility();
    background_to_palette(s_art ? s_art->palette : NULL);

    if (s_retiring_art) {
        lv_obj_clear_flag(s_cover_old, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_opa(s_cover_old, LV_OPA_COVER, 0);
        s_old_zoom.img = s_cover_old;
        s_old_zoom.base_zoom = art_base_zoom(s_retiring_art);
        lv_img_set_src(s_cover_old, &s_retiring_art->img);
        lv_obj_center(s_cover_old);
        lv_anim_t old_zoom;
        lv_anim_init(&old_zoom);
        lv_anim_set_var(&old_zoom, &s_old_zoom);
        lv_anim_set_values(&old_zoom, 256, 245);
        lv_anim_set_time(&old_zoom, 220);
        lv_anim_set_exec_cb(&old_zoom, cover_zoom_exec);
        lv_anim_start(&old_zoom);
        lv_anim_t old_opa;
        lv_anim_init(&old_opa);
        lv_anim_set_var(&old_opa, s_cover_old);
        lv_anim_set_values(&old_opa, LV_OPA_COVER, LV_OPA_TRANSP);
        lv_anim_set_time(&old_opa, 200);
        lv_anim_set_exec_cb(&old_opa, opa_exec);
        lv_anim_start(&old_opa);
    } else {
        lv_obj_add_flag(s_cover_old, LV_OBJ_FLAG_HIDDEN);
    }

    if (s_art) {
        lv_obj_clear_flag(s_cover_new, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_opa(s_cover_new, LV_OPA_TRANSP, 0);
        s_new_zoom.img = s_cover_new;
        s_new_zoom.base_zoom = art_base_zoom(s_art);
        lv_img_set_src(s_cover_new, &s_art->img);
        lv_obj_center(s_cover_new);
        cover_zoom_exec(&s_new_zoom, 245);

        lv_anim_t zoom;
        lv_anim_init(&zoom);
        lv_anim_set_var(&zoom, &s_new_zoom);
        lv_anim_set_values(&zoom, 245, 266);
        lv_anim_set_time(&zoom, 180);
        lv_anim_set_exec_cb(&zoom, cover_zoom_exec);
        lv_anim_set_path_cb(&zoom, lv_anim_path_ease_out);
        lv_anim_set_ready_cb(&zoom, cover_new_overshoot_ready);
        lv_anim_start(&zoom);
        lv_anim_t opa;
        lv_anim_init(&opa);
        lv_anim_set_var(&opa, s_cover_new);
        lv_anim_set_values(&opa, LV_OPA_TRANSP, LV_OPA_COVER);
        lv_anim_set_time(&opa, 200);
        lv_anim_set_exec_cb(&opa, opa_exec);
        lv_anim_start(&opa);
    } else {
        lv_obj_add_flag(s_cover_new, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_cover_card, LV_OBJ_FLAG_HIDDEN);
        /* 没有新图时无需等交叉动画，旧图可直接退休。 */
        cover_transition_finish();
    }
    spectrum_refresh();
    ui_page_music_sync_visibility();
}

static void voice_panel_y_exec(void *var, int32_t value)
{
    s_voice_panel_y = value;
    lv_obj_set_y((lv_obj_t *)var, value);
}

static void voice_panel_hide_ready(lv_anim_t *a)
{
    lv_obj_add_flag((lv_obj_t *)a->var, LV_OBJ_FLAG_HIDDEN);
}

void ui_page_music_set_state(ui_state_t state)
{
    s_state = state;
    bool voice = state == UI_STATE_LISTENING || state == UI_STATE_THINKING || state == UI_STATE_SPEAKING;
    lv_anim_del(s_cover_card, card_zoom_exec);
    lv_anim_t zoom;
    lv_anim_init(&zoom);
    lv_anim_set_var(&zoom, s_cover_card);
    lv_anim_set_values(&zoom, lv_obj_get_style_transform_zoom(s_cover_card, 0), voice ? 205 : 256);
    lv_anim_set_time(&zoom, 220);
    lv_anim_set_exec_cb(&zoom, card_zoom_exec);
    lv_anim_set_path_cb(&zoom, lv_anim_path_ease_out);
    lv_anim_start(&zoom);

    lv_anim_del(s_voice_panel, NULL);
    if (voice) {
        lv_obj_clear_flag(s_voice_panel, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_voice_panel);
    }
    lv_anim_t panel;
    lv_anim_init(&panel);
    lv_anim_set_var(&panel, s_voice_panel);
    lv_anim_set_values(&panel, s_voice_panel_y, voice ? 192 : 240);
    lv_anim_set_time(&panel, 220);
    lv_anim_set_exec_cb(&panel, voice_panel_y_exec);
    lv_anim_set_path_cb(&panel, lv_anim_path_ease_out);
    if (!voice) lv_anim_set_ready_cb(&panel, voice_panel_hide_ready);
    lv_anim_start(&panel);

    lv_color_t color = state == UI_STATE_LISTENING ? UI_COLOR_LISTEN :
                       state == UI_STATE_THINKING ? UI_COLOR_THINK : lv_color_hex(0x7EC8FF);
    for (int i = 0; i < SPECTRUM_COUNT; i++) {
        lv_obj_set_style_bg_color(s_voice_bars[i], color, 0);
    }
    ui_page_music_sync_visibility();
}

void ui_page_music_set_rms(int rms)
{
    s_mic_rms = clamp100(rms);
}

void ui_page_music_set_output_rms(int rms)
{
    s_output_rms = clamp100(rms);
}

void ui_page_music_set_pcm(int packed_bands, int output_rms)
{
    for (int i = 0; i < 4; i++) s_bands[i] = (packed_bands >> (i * 8)) & 0xFF;
    s_output_rms = clamp100(output_rms);
    if (!music_page_visible()) return;
    spectrum_refresh();
    /* bass 只给封面 0–3% 呼吸；语音让位时由 80% 动画独占缩放。 */
    if (s_state == UI_STATE_IDLE && s_art && s_playing) {
        lv_obj_set_style_transform_zoom(s_cover_card, 256 + s_bands[0] * 3 / 100, 0);
    }
}

static void voice_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!music_page_visible()) {
        ui_page_music_sync_visibility();
        return;
    }
    int level = s_state == UI_STATE_SPEAKING ? s_output_rms : s_mic_rms;
    for (int i = 0; i < SPECTRUM_COUNT; i++) {
        int h = 4 + level * (45 + (i * 17 + level) % 55) / 100 * 28 / 100;
        if (s_state == UI_STATE_THINKING) h = 5 + (i % 3) * 4;
        lv_obj_set_height(s_voice_bars[i], h);
        lv_obj_set_y(s_voice_bars[i], 36 - h);
    }
}

void ui_page_music_set_display_off(bool off)
{
    if (s_display_off == off) return;
    s_display_off = off;
    ui_page_music_sync_visibility();
    if (!off && music_page_visible()) spectrum_refresh();
}

static void volume_click_cb(lv_event_t *e)
{
    (void)e;
    ui_screensaver_activity();
    ui_quick_panel_open_volume();
}

/* C 回调单独写，三个按钮都只投现有音乐控制意图。 */
static void control_cb(lv_event_t *e)
{
    intent_post((intent_type_t)(intptr_t)lv_event_get_user_data(e), 0);
}

static lv_obj_t *make_control(lv_obj_t *parent, int x, const char *symbol, intent_type_t intent)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, 72, 44);
    lv_obj_set_pos(btn, x, 188);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x101114), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_60, 0);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, control_cb, LV_EVENT_CLICKED, (void *)(intptr_t)intent);
    lv_obj_t *icon = lv_label_create(btn);
    lv_label_set_text(icon, symbol);
    lv_obj_set_style_text_font(icon, UI_FONT_NUM_L, 0);
    lv_obj_set_style_text_color(icon, UI_COLOR_TEXT, 0);
    lv_obj_center(icon);
    return btn;
}

void ui_page_music_create(lv_obj_t *parent)
{
    s_page = parent;
    lv_obj_set_style_bg_color(parent, lv_color_hex(0x15171C), 0);
    lv_obj_set_style_bg_grad_color(parent, lv_color_hex(0x0B0C0E), 0);
    lv_obj_set_style_bg_grad_dir(parent, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);

    lv_obj_t *shade = lv_obj_create(parent);
    lv_obj_set_size(shade, 320, 240);
    lv_obj_set_pos(shade, 0, 0);
    lv_obj_set_style_bg_color(shade, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(shade, LV_OPA_30, 0);  /* 30% 黑遮罩，无逐帧模糊 */
    lv_obj_set_style_border_width(shade, 0, 0);
    lv_obj_set_style_pad_all(shade, 0, 0);
    lv_obj_clear_flag(shade, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_cover_card = lv_obj_create(parent);
    lv_obj_set_size(s_cover_card, COVER_SIZE, COVER_SIZE);
    lv_obj_set_pos(s_cover_card, 76, 8);
    lv_obj_set_style_radius(s_cover_card, 8, 0);
    lv_obj_set_style_bg_color(s_cover_card, lv_color_hex(0x26292E), 0);
    lv_obj_set_style_bg_opa(s_cover_card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_cover_card, 0, 0);
    lv_obj_set_style_shadow_width(s_cover_card, 0, 0);
    lv_obj_set_style_pad_all(s_cover_card, 0, 0);
    lv_obj_set_style_clip_corner(s_cover_card, true, 0);
    lv_obj_clear_flag(s_cover_card, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    s_cover_old = lv_img_create(s_cover_card);
    s_cover_new = lv_img_create(s_cover_card);
    /* 显式走 LVGL 插值缩放，避免封面放大或缩小时退化为最近邻。 */
    lv_img_set_antialias(s_cover_old, true);
    lv_img_set_antialias(s_cover_new, true);
    lv_obj_center(s_cover_old);
    lv_obj_center(s_cover_new);
    lv_obj_add_flag(s_cover_old, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_cover_new, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_cover_card, LV_OBJ_FLAG_HIDDEN);

    static const lv_point_t segment_points[] = { {0, 4}, {20, 4} };
    for (int i = 0; i < SPECTRUM_COUNT; i++) {
        int angle = i * 360 / SPECTRUM_COUNT;
        int x = 160 + 88 * lv_trigo_sin(angle + 90) / 32768;
        int y = 92 + 88 * lv_trigo_sin(angle) / 32768;
        s_segments[i] = lv_line_create(parent);
        lv_line_set_points(s_segments[i], segment_points, 2);
        lv_obj_set_size(s_segments[i], 20, 8);
        lv_obj_set_pos(s_segments[i], x - 10, y - 4);
        lv_obj_set_style_line_color(s_segments[i], lv_color_hex(0x7EC8FF), 0);
        lv_obj_set_style_line_width(s_segments[i], 3, 0);
        lv_obj_set_style_line_rounded(s_segments[i], true, 0);
        lv_obj_set_style_transform_angle(s_segments[i], (angle + 90) * 10, 0);
        lv_obj_add_flag(s_segments[i], LV_OBJ_FLAG_HIDDEN);

        s_bars[i] = lv_obj_create(parent);
        lv_obj_set_size(s_bars[i], SPECTRUM_BAR_W, 24);
        lv_obj_set_pos(s_bars[i], 8 + i * SPECTRUM_STEP, SPECTRUM_BASE_Y - 24);
        lv_obj_set_style_radius(s_bars[i], SPECTRUM_BAR_W / 2, 0);
        lv_obj_set_style_bg_color(s_bars[i], lv_color_hex(0x7EC8FF), 0);
        lv_obj_set_style_bg_opa(s_bars[i], 100, 0);
        lv_obj_set_style_border_width(s_bars[i], 0, 0);
        lv_obj_set_style_pad_all(s_bars[i], 0, 0);
        lv_obj_clear_flag(s_bars[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    }

    /* 状态栏移除后的唯一音量落点：远端/本机 UI_EVT_VOLUME 都实时更新这里。 */
    s_volume_label = lv_label_create(parent);
    lv_obj_set_size(s_volume_label, 66, 20);
    lv_obj_set_pos(s_volume_label, 242, 18);
    lv_obj_set_style_text_font(s_volume_label, UI_FONT_NUM_XS, 0);
    lv_obj_set_style_text_color(s_volume_label, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_align(s_volume_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_add_flag(s_volume_label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_volume_label, 6);
    lv_obj_add_event_cb(s_volume_label, volume_click_cb, LV_EVENT_CLICKED, NULL);
    ui_page_music_set_volume(s_volume);

    make_control(parent, 52, LV_SYMBOL_PREV, INTENT_MUSIC_PREV);
    lv_obj_t *play = make_control(parent, 124, LV_SYMBOL_PLAY, INTENT_MUSIC_TOGGLE);
    s_play_icon = lv_obj_get_child(play, 0);
    make_control(parent, 196, LV_SYMBOL_NEXT, INTENT_MUSIC_NEXT);

    s_voice_panel = lv_obj_create(parent);
    lv_obj_set_size(s_voice_panel, 320, 48);
    lv_obj_set_pos(s_voice_panel, 0, 240);
    lv_obj_set_style_bg_color(s_voice_panel, lv_color_hex(0x15171C), 0);
    lv_obj_set_style_bg_opa(s_voice_panel, LV_OPA_90, 0);
    lv_obj_set_style_radius(s_voice_panel, 16, 0);
    lv_obj_set_style_border_width(s_voice_panel, 0, 0);
    lv_obj_set_style_pad_all(s_voice_panel, 0, 0);
    lv_obj_clear_flag(s_voice_panel, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    for (int i = 0; i < SPECTRUM_COUNT; i++) {
        s_voice_bars[i] = lv_obj_create(s_voice_panel);
        lv_obj_set_size(s_voice_bars[i], 7, 5);
        lv_obj_set_pos(s_voice_bars[i], 115 + i * 14, 31);
        lv_obj_set_style_radius(s_voice_bars[i], 4, 0);
        lv_obj_set_style_bg_color(s_voice_bars[i], UI_COLOR_LISTEN, 0);
        lv_obj_set_style_border_width(s_voice_bars[i], 0, 0);
        lv_obj_set_style_pad_all(s_voice_bars[i], 0, 0);
        lv_obj_clear_flag(s_voice_bars[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    }
    lv_obj_add_flag(s_voice_panel, LV_OBJ_FLAG_HIDDEN);
    s_voice_timer = lv_timer_create(voice_timer_cb, 60, NULL);
    s_spectrum_timer = lv_timer_create(spectrum_timer_cb, SPECTRUM_IDLE_MS, NULL);
    ui_page_music_sync_visibility();
}

void ui_page_music_set_playing(bool playing)
{
    s_playing = playing;
    if (s_play_icon) lv_label_set_text(s_play_icon, playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    if (music_page_visible()) spectrum_refresh();
}

void ui_page_music_next_track(void)
{
    s_track_idx = (s_track_idx + 1) % 5;
    background_to_palette(s_demo_palettes[s_track_idx]);
}

void ui_page_music_prev_track(void)
{
    s_track_idx = (s_track_idx + 4) % 5;
    background_to_palette(s_demo_palettes[s_track_idx]);
}

void ui_page_music_set_volume(int vol)
{
    s_volume = clamp100(vol);
    if (s_volume_label) {
        lv_label_set_text_fmt(s_volume_label, LV_SYMBOL_VOLUME_MAX " %d%%", s_volume);
    }
}
void ui_page_music_set_airplay(bool active)
{
    s_airplay = active;
    if (!active) ui_page_music_set_artwork(NULL);
}
void ui_page_music_set_meta(const char *text) { (void)text; /* v3 曲名省略，避免文字抢封面 */ }
void ui_page_music_set_progress(int pos_sec, int dur_sec) { (void)pos_sec; (void)dur_sec; }
