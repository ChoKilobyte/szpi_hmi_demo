/* 音乐页：AirPlay/本地 Tab、正方形封面 + 曲名/来源/只读进度条、圆形控制键、音量。
 * 切歌时整块「正在播放」区域滑出/滑入；进度条只读，无旋钮、不可拖动。 */

#include "ui_page_music.h"
#include <stdlib.h>
#include "ui_theme.h"
#include "ui_intent.h"

/* 假曲目表（离线演示） */
static const char *const s_tracks[] = {
    "K歌之王 — 陈奕迅",
    "晴天 — 周杰伦",
    "平凡之路 — 朴树",
    "起风了 — 买辣椒也用券",
    "夜空中最亮的星 — 逃跑计划",
};
#define TRACK_CNT  (sizeof(s_tracks) / sizeof(s_tracks[0]))
#define TRACK_LEN_S  221   /* 假时长 3:41 */

#define COVER_SIZE   84
#define NOW_X        12
#define NOW_OUT_X    (-320)

static lv_obj_t *s_track_label = NULL;
static lv_obj_t *s_bar = NULL;
static lv_obj_t *s_time_label = NULL;
static lv_obj_t *s_play_btn_label = NULL;
static lv_obj_t *s_vol_slider = NULL;
static lv_obj_t *s_vol_label = NULL;
static lv_obj_t *s_tab_airplay = NULL;
static lv_obj_t *s_tab_local = NULL;
static lv_obj_t *s_now_area = NULL;

static int s_track_idx = 0;
static int s_progress = 83;      /* 1:23 起播 */
static int s_track_len = TRACK_LEN_S;   /* 假时长；收到 AirPlay 元数据后换成真实时长 */
static bool s_playing = false;
static bool s_airplay = false;
static bool s_slide_forward = true;   /* 切歌滑动方向：true=下一首（左出右进） */
static int s_volume = 70;

static lv_obj_t *s_src_label = NULL;
static lv_obj_t *s_cover = NULL;
static lv_obj_t *s_cover_note = NULL;
static lv_obj_t *s_cover_img = NULL;
static lv_img_dsc_t *s_art_dsc = NULL;   /* 当前封面（已解码 RGB565，本文件持有所有权） */

static void refresh_time(void);
static void cover_apply_art(void);
static void art_dsc_free(lv_img_dsc_t *d);

/* AirPlay 会话：来源行随会话状态变化（结束回占位文案 + 清封面） */
void ui_page_music_set_airplay(bool active)
{
    s_airplay = active;
    if (s_src_label) {
        lv_label_set_text(s_src_label, active ? "已连接" : "iPhone 投放");
        lv_obj_set_style_text_color(s_src_label,
                                    active ? UI_COLOR_MUSIC : UI_COLOR_CAPTION, 0);
    }
    if (!active) {
        /* 会话结束：清掉封面回 ♪ 占位；进度条停在原位（下次会话由远端进度校正） */
        art_dsc_free(s_art_dsc);
        s_art_dsc = NULL;
        cover_apply_art();
    }
}

/* 远端元数据：曲名/艺术家直接覆盖假曲目 */
void ui_page_music_set_meta(const char *text)
{
    if (text == NULL || text[0] == '\0' || s_now_area == NULL) return;
    lv_anim_del(s_now_area, NULL);
    lv_obj_set_x(s_now_area, NOW_X);   /* 取消可能残留的滑动动画位移 */
    lv_label_set_text(s_track_label, text);
}

/* 元数据里的真实时长/位置：AirPlay 进度事件每秒/每次变化都会来，直接校正 */
void ui_page_music_set_progress(int pos_sec, int dur_sec)
{
    if (dur_sec > 0) {
        s_track_len = dur_sec;
        lv_bar_set_range(s_bar, 0, s_track_len);
    }
    if (pos_sec >= 0) {
        s_progress = pos_sec;
        if (s_track_len > 0 && s_progress > s_track_len) s_progress = s_track_len;
    }
    refresh_time();
}

/* 封面：接管 main 解码好的 lv_img_dsc_t*（NULL = 清除回占位） */
void ui_page_music_set_artwork(void *img_dsc)
{
    lv_img_dsc_t *d = (lv_img_dsc_t *)img_dsc;
    if (s_art_dsc && s_art_dsc != d) {
        art_dsc_free(s_art_dsc);
    }
    s_art_dsc = d;
    cover_apply_art();
}

static void art_dsc_free(lv_img_dsc_t *d)
{
    if (!d) return;
    if (d->data) {
        free((void *)d->data);
    }
    free(d);
}

/* 把当前封面贴到正方形封面卡片上（zoom 适配，保持正方形比例） */
static void cover_apply_art(void)
{
    if (s_cover == NULL) return;

    if (s_art_dsc == NULL || s_art_dsc->data == NULL ||
        s_art_dsc->header.w == 0 || s_art_dsc->header.h == 0) {
        if (s_cover_img) {
            lv_obj_add_flag(s_cover_img, LV_OBJ_FLAG_HIDDEN);
        }
        if (s_cover_note) {
            lv_obj_clear_flag(s_cover_note, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    if (s_cover_img == NULL) {
        s_cover_img = lv_img_create(s_cover);
        lv_obj_center(s_cover_img);
    }
    lv_img_set_src(s_cover_img, s_art_dsc);

    /* 适配到卡片内 84×84：zoom 单位 1/256，>256 表示放大 */
    int32_t maxdim = s_art_dsc->header.w > s_art_dsc->header.h
                         ? s_art_dsc->header.w : s_art_dsc->header.h;
    int32_t zoom = (maxdim > 0) ? (COVER_SIZE * 256) / maxdim : 256;
    if (zoom > 512) zoom = 512;     /* 小图最多放大 2×，避免糊成马赛克 */
    lv_img_set_zoom(s_cover_img, (uint16_t)zoom);
    lv_obj_clear_flag(s_cover_img, LV_OBJ_FLAG_HIDDEN);
    if (s_cover_note) {
        lv_obj_add_flag(s_cover_note, LV_OBJ_FLAG_HIDDEN);
    }
}

/*---------------- 切歌滑动动画（整块 now_area 左右滑出/滑入） ----------------*/

static void now_x_anim_exec(void *var, int32_t v)
{
    lv_obj_set_x((lv_obj_t *)var, (lv_coord_t)v);
}

static void track_anim_out_ready(lv_anim_t *a)
{
    (void)a;
    /* 滑出完成：换曲名，从另一侧滑入（下一首从右、上一首从左） */
    lv_label_set_text(s_track_label, s_tracks[s_track_idx]);
    lv_coord_t from = s_slide_forward ? 320 : -320;
    lv_obj_set_x(s_now_area, from);
    lv_anim_t in;
    lv_anim_init(&in);
    lv_anim_set_var(&in, s_now_area);
    lv_anim_set_values(&in, from, NOW_X);
    lv_anim_set_time(&in, UI_ANIM_MS);
    lv_anim_set_exec_cb(&in, now_x_anim_exec);
    lv_anim_set_path_cb(&in, lv_anim_path_ease_out);
    lv_anim_start(&in);
}

static void track_slide_anim(bool forward)
{
    s_slide_forward = forward;
    lv_anim_del(s_now_area, now_x_anim_exec);

    lv_anim_t out;
    lv_anim_init(&out);
    lv_anim_set_var(&out, s_now_area);
    lv_anim_set_values(&out, NOW_X, forward ? NOW_OUT_X : 320);
    lv_anim_set_time(&out, UI_ANIM_FAST_MS);
    lv_anim_set_exec_cb(&out, now_x_anim_exec);
    lv_anim_set_path_cb(&out, lv_anim_path_ease_in);
    lv_anim_set_ready_cb(&out, track_anim_out_ready);
    lv_anim_start(&out);
}

static void refresh_time(void)
{
    lv_bar_set_value(s_bar, s_progress, LV_ANIM_ON);
    lv_label_set_text_fmt(s_time_label, "%d:%02d / %d:%02d",
                          s_progress / 60, s_progress % 60,
                          s_track_len / 60, s_track_len % 60);
}

/* 播放中进度条自动前进：
 *  - AirPlay 会话：每秒 +1s 做插值平滑，真实进度事件到达时由 set_progress 校正；
 *  - 本地演示：走假曲目，到末尾自动下一首。 */
static void progress_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_playing) return;
    if (s_progress < s_track_len) {
        s_progress++;
        refresh_time();
        return;
    }
    if (!s_airplay) {
        ui_page_music_next_track();   /* 本地假曲目播完自动下一首 */
    }
}

void ui_page_music_set_playing(bool playing)
{
    s_playing = playing;
    if (s_play_btn_label) {
        lv_label_set_text(s_play_btn_label, playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    }
}

void ui_page_music_next_track(void)
{
    s_track_idx = (s_track_idx + 1) % TRACK_CNT;
    s_progress = 0;
    track_slide_anim(true);
    refresh_time();
}

/* 本地演示的「上一首」语义：播放超过 3s 先回本曲开头，否则切上一首。
 * AirPlay 会话中不会走到这里——main 直接把按钮转给 DACP previtem。 */
void ui_page_music_prev_track(void)
{
    if (s_progress > 3) {
        s_progress = 0;
        refresh_time();
        return;
    }
    s_track_idx = (s_track_idx + TRACK_CNT - 1) % TRACK_CNT;
    s_progress = 0;
    track_slide_anim(false);
    refresh_time();
}

void ui_page_music_set_volume(int vol)
{
    if (vol == s_volume) return;   /* 防回环：UI→意图→UI 同值不重复刷 */
    s_volume = vol;
    if (s_vol_slider == NULL) return;   /* 建页前的早到事件只记状态 */
    lv_slider_set_value(s_vol_slider, vol, LV_ANIM_ON);
    lv_label_set_text_fmt(s_vol_label, "%d", vol);
}

/*---------------- 事件 ----------------*/

static void vol_slider_cb(lv_event_t *e)
{
    int v = lv_slider_get_value(lv_event_get_target(e));
    if (v != s_volume) {
        intent_post(INTENT_VOL_SET, v);   /* 统一走意图总线 → 状态单一数据源 */
    }
}

static void ctrl_btn_cb(lv_event_t *e)
{
    int id = (int)(intptr_t)lv_event_get_user_data(e);
    switch (id) {
    case 0: intent_post(INTENT_MUSIC_PREV, 0);   break;   /* ⏮：AirPlay→DACP，本地→回开头/上一首 */
    case 1: intent_post(INTENT_MUSIC_TOGGLE, 0); break;
    case 2: intent_post(INTENT_MUSIC_NEXT, 0);   break;   /* 与摇晃手势同一路由 */
    }
}

/* Tab 切换：白底选中 / 深色未选（与参考项目的白强调一致） */
static void tab_apply(lv_obj_t *btn, bool selected)
{
    ui_theme_apply_pill(btn, selected);
    lv_obj_t *lb = lv_obj_get_child(btn, 0);
    if (lb) {
        lv_obj_set_style_text_color(lb,
                                    selected ? UI_COLOR_ON_ACCENT : UI_COLOR_CAPTION, 0);
    }
}

static void tab_cb(lv_event_t *e)
{
    lv_obj_t *self = lv_event_get_target(e);
    lv_obj_t *other = (self == s_tab_airplay) ? s_tab_local : s_tab_airplay;
    tab_apply(self, true);
    tab_apply(other, false);
}

/*---------------- 建页 ----------------*/

static lv_obj_t *make_tab(lv_obj_t *parent, int x, int w, const char *text, bool sel)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, w, 24);
    lv_obj_set_pos(btn, x, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    ui_theme_apply_pill(btn, sel);
    ui_theme_add_press_bounce(btn);
    lv_obj_add_event_cb(btn, tab_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lb = lv_label_create(btn);
    lv_label_set_text(lb, text);
    lv_obj_set_style_text_font(lb, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(lb, sel ? UI_COLOR_ON_ACCENT : UI_COLOR_CAPTION, 0);
    lv_obj_center(lb);
    return btn;
}

/* 圆形控制键：主键白底黑图标，次键白色 20% 底 + 白图标 */
static lv_obj_t *make_ctrl_btn(lv_obj_t *parent, int x, int y, int size,
                               const char *symbol, int id, bool primary)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_size(btn, size, size);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, UI_COLOR_TEXT, 0);
    lv_obj_set_style_bg_opa(btn, primary ? LV_OPA_COVER : LV_OPA_20, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0xD6D6D6), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, primary ? LV_OPA_COVER : LV_OPA_30, LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(btn, 4);
    ui_theme_add_press_bounce(btn);
    lv_obj_add_event_cb(btn, ctrl_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)id);

    lv_obj_t *lb = lv_label_create(btn);
    lv_label_set_text(lb, symbol);
    lv_obj_set_style_text_font(lb, primary ? UI_FONT_NUM_M : UI_FONT_NUM_S, 0);
    lv_obj_set_style_text_color(lb, primary ? UI_COLOR_ON_ACCENT : UI_COLOR_TEXT, 0);
    lv_obj_center(lb);
    return btn;
}

void ui_page_music_create(lv_obj_t *parent)
{
    /* AirPlay / 本地 Tab（纯展示，白底表示当前来源） */
    s_tab_airplay = make_tab(parent, 12, 80, "AirPlay", true);
    s_tab_local   = make_tab(parent, 98, 64, "本地", false);

    /* 整块「正在播放」区域：封面 + 曲名 + 来源 + 进度/时长，切歌时整体滑动 */
    s_now_area = lv_obj_create(parent);
    lv_obj_set_size(s_now_area, 296, COVER_SIZE);
    lv_obj_set_pos(s_now_area, NOW_X, 30);
    lv_obj_set_style_bg_opa(s_now_area, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_now_area, 0, 0);
    lv_obj_set_style_pad_all(s_now_area, 0, 0);
    lv_obj_clear_flag(s_now_area, LV_OBJ_FLAG_SCROLLABLE);

    /* 正方形封面卡片（参考项目 240×240 封面卡的小屏版本） */
    s_cover = lv_obj_create(s_now_area);
    lv_obj_set_size(s_cover, COVER_SIZE, COVER_SIZE);
    lv_obj_set_pos(s_cover, 0, 0);
    ui_theme_apply_card(s_cover);
    lv_obj_set_style_clip_corner(s_cover, true, 0);
    lv_obj_clear_flag(s_cover, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(s_cover, 0, 0);
    s_cover_note = lv_label_create(s_cover);
    lv_label_set_text(s_cover_note, LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_font(s_cover_note, UI_FONT_NUM_L, 0);
    lv_obj_set_style_text_color(s_cover_note, UI_COLOR_TEXT, 0);
    lv_obj_center(s_cover_note);

    /* 右列：曲名 18 号白 / 来源 18 号灰 / 进度 6px / 时长 14 号 */
    s_track_label = lv_label_create(s_now_area);
    lv_label_set_text(s_track_label, s_tracks[0]);
    lv_obj_set_style_text_font(s_track_label, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(s_track_label, UI_COLOR_TEXT, 0);
    lv_obj_set_width(s_track_label, 200);
    lv_obj_set_style_text_align(s_track_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_long_mode(s_track_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_pos(s_track_label, 96, 2);

    s_src_label = lv_label_create(s_now_area);
    lv_label_set_text(s_src_label, "iPhone 投放");
    lv_obj_set_style_text_font(s_src_label, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(s_src_label, UI_COLOR_CAPTION, 0);
    lv_obj_set_pos(s_src_label, 96, 26);

    s_bar = lv_bar_create(s_now_area);
    lv_obj_set_size(s_bar, 200, 6);
    lv_obj_set_pos(s_bar, 96, 56);
    lv_bar_set_range(s_bar, 0, TRACK_LEN_S);
    lv_obj_set_style_bg_color(s_bar, UI_COLOR_TRACK, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar, UI_COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bar, 3, LV_PART_INDICATOR);

    s_time_label = lv_label_create(s_now_area);
    lv_obj_set_style_text_font(s_time_label, UI_FONT_NUM_XS, 0);
    lv_obj_set_style_text_color(s_time_label, UI_COLOR_CAPTION, 0);
    lv_obj_set_pos(s_time_label, 96, 64);
    refresh_time();

    /* 播放控制 ⏮ ⏯ ⏭：中间主键 52，两侧 40，点击区各外扩 10 */
    make_ctrl_btn(parent, 70,  126, 40, LV_SYMBOL_PREV, 0, false);
    lv_obj_t *play_btn = make_ctrl_btn(parent, 134, 120, 52, LV_SYMBOL_PLAY, 1, true);
    s_play_btn_label = lv_obj_get_child(play_btn, 0);
    make_ctrl_btn(parent, 210, 126, 40, LV_SYMBOL_NEXT, 2, false);

    /* 音量行：图标 + 细滑条 + 数值（任何通道改音量这里都跟着动） */
    lv_obj_t *vol_icon = lv_label_create(parent);
    lv_label_set_text(vol_icon, LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_style_text_font(vol_icon, UI_FONT_NUM_XS, 0);
    lv_obj_set_style_text_color(vol_icon, UI_COLOR_CAPTION, 0);
    lv_obj_set_pos(vol_icon, 12, 175);

    s_vol_slider = lv_slider_create(parent);
    lv_obj_set_size(s_vol_slider, 196, 6);
    lv_obj_set_pos(s_vol_slider, 32, 181);
    lv_slider_set_range(s_vol_slider, 0, 100);
    lv_slider_set_value(s_vol_slider, s_volume, LV_ANIM_OFF);
    ui_theme_apply_slider(s_vol_slider);
    lv_obj_add_event_cb(s_vol_slider, vol_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);

    s_vol_label = lv_label_create(parent);
    lv_label_set_text_fmt(s_vol_label, "%d", s_volume);
    lv_obj_set_style_text_font(s_vol_label, UI_FONT_NUM_XS, 0);
    lv_obj_set_style_text_color(s_vol_label, UI_COLOR_CAPTION, 0);
    lv_obj_set_pos(s_vol_label, 240, 175);

    lv_timer_create(progress_timer_cb, 1000, NULL);
}
