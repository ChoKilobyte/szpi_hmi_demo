#include "ui_page_home.h"

#include <string.h>

#include "ui_face.h"
#include "ui_quick_panel.h"
#include "ui_screensaver.h"
#include "ui_theme.h"

#define WAVE_COUNT 7
#define QUICK_PANEL_LONG_PRESS_MS 600

static lv_obj_t *s_face;
static lv_obj_t *s_subtitle;
static lv_obj_t *s_wave[WAVE_COUNT];
static lv_timer_t *s_sub_hide_timer;
static ui_state_t s_state = UI_STATE_IDLE;
static int s_rms;
static int s_output_rms;
static bool s_subtitles_enabled;      /* 默认关字幕，协议文本仍由音频输出 */
static char s_pending_subtitle[64];
static uint32_t s_press_start;
static bool s_long_fired;

static void face_click_cb(lv_event_t *e)
{
    (void)e;
    /* LVGL 长按松手仍会发 CLICKED；呼出面板后不能顺带触发 PTT。 */
    if (s_long_fired) return;
    intent_post(INTENT_PTT, 0);
}

static void home_press_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_press_start = lv_tick_get();
        s_long_fired = false;
        ui_screensaver_activity();
    } else if ((code == LV_EVENT_LONG_PRESSED || code == LV_EVENT_LONG_PRESSED_REPEAT) &&
               !s_long_fired && lv_tick_elaps(s_press_start) >= QUICK_PANEL_LONG_PRESS_MS) {
        s_long_fired = true;
        if (ui_quick_panel_is_visible()) ui_quick_panel_close();
        else ui_quick_panel_open();
    }
}

static void subtitle_opa_exec(void *var, int32_t value)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

static void subtitle_y_exec(void *var, int32_t value)
{
    lv_obj_set_y((lv_obj_t *)var, (lv_coord_t)value);
}

static void subtitle_hide_ready(lv_anim_t *a)
{
    lv_obj_add_flag((lv_obj_t *)a->var, LV_OBJ_FLAG_HIDDEN);
}

static void subtitle_fade_out(void)
{
    if (s_subtitle == NULL || lv_obj_has_flag(s_subtitle, LV_OBJ_FLAG_HIDDEN)) return;
    lv_anim_del(s_subtitle, NULL);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_subtitle);
    lv_anim_set_values(&a, LV_OPA_COVER, LV_OPA_TRANSP);
    lv_anim_set_time(&a, 220);
    lv_anim_set_exec_cb(&a, subtitle_opa_exec);
    lv_anim_set_ready_cb(&a, subtitle_hide_ready);
    lv_anim_start(&a);
}

static void subtitle_hide_timer_cb(lv_timer_t *timer)
{
    lv_timer_pause(timer);
    subtitle_fade_out();
}

static void subtitle_show(const char *text)
{
    if (!s_subtitles_enabled || text == NULL || text[0] == '\0' || s_state != UI_STATE_SPEAKING) {
        return;
    }
    /* 最多 12 个 UTF-8 码点，避免按字节截断中文。 */
    char short_text[64];
    int chars = 0, src = 0, dst = 0;
    while (text[src] && chars < 12 && dst < (int)sizeof(short_text) - 4) {
        int len = ((unsigned char)text[src] & 0x80) == 0 ? 1 :
                  ((unsigned char)text[src] & 0xE0) == 0xC0 ? 2 :
                  ((unsigned char)text[src] & 0xF0) == 0xE0 ? 3 : 4;
        for (int j = 0; j < len && text[src]; j++) short_text[dst++] = text[src++];
        chars++;
    }
    short_text[dst] = '\0';

    lv_timer_pause(s_sub_hide_timer);
    lv_anim_del(s_subtitle, NULL);
    lv_label_set_text(s_subtitle, short_text);
    lv_obj_clear_flag(s_subtitle, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_opa(s_subtitle, LV_OPA_TRANSP, 0);
    lv_obj_set_y(s_subtitle, 204);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_subtitle);
    lv_anim_set_values(&a, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_time(&a, 220);
    lv_anim_set_exec_cb(&a, subtitle_opa_exec);
    lv_anim_start(&a);
    lv_anim_t y;
    lv_anim_init(&y);
    lv_anim_set_var(&y, s_subtitle);
    lv_anim_set_values(&y, 204, 192);
    lv_anim_set_time(&y, 220);
    lv_anim_set_path_cb(&y, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&y, subtitle_y_exec);
    lv_anim_start(&y);
}

void ui_page_home_create(lv_obj_t *parent)
{
    lv_obj_add_flag(parent, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(parent, home_press_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(parent, home_press_cb, LV_EVENT_LONG_PRESSED, NULL);
    lv_obj_add_event_cb(parent, home_press_cb, LV_EVENT_LONG_PRESSED_REPEAT, NULL);

    s_face = ui_face_create(parent, 144);
    lv_obj_set_pos(s_face, 80, 18);      /* 含状态弧共 160px，短句区留在脸下方 */
    lv_obj_add_flag(s_face, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_event_cb(s_face, face_click_cb, LV_EVENT_CLICKED, NULL);

    s_subtitle = lv_label_create(parent);
    lv_obj_set_size(s_subtitle, 296, 30);
    lv_obj_set_pos(s_subtitle, 12, 192);
    lv_obj_set_style_text_font(s_subtitle, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(s_subtitle, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_align(s_subtitle, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_flag(s_subtitle, LV_OBJ_FLAG_HIDDEN);

    const int gap = 8;
    const int width = 7;
    const int total = WAVE_COUNT * width + (WAVE_COUNT - 1) * gap;
    for (int i = 0; i < WAVE_COUNT; i++) {
        s_wave[i] = lv_obj_create(parent);
        lv_obj_set_size(s_wave[i], width, 4 + i % 3);
        lv_obj_set_pos(s_wave[i], (320 - total) / 2 + i * (width + gap), 222 - (4 + i % 3));
        lv_obj_set_style_radius(s_wave[i], 4, 0);
        lv_obj_set_style_bg_color(s_wave[i], UI_COLOR_LISTEN, 0);
        lv_obj_set_style_border_width(s_wave[i], 0, 0);
        lv_obj_set_style_pad_all(s_wave[i], 0, 0);
        lv_obj_clear_flag(s_wave[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(s_wave[i], LV_OBJ_FLAG_HIDDEN);
    }
    s_sub_hide_timer = lv_timer_create(subtitle_hide_timer_cb, 2000, NULL);
    lv_timer_pause(s_sub_hide_timer);
}

void ui_page_home_set_state(ui_state_t state)
{
    s_state = state;
    ui_face_set_voice_state(s_face, state);
    for (int i = 0; i < WAVE_COUNT; i++) {
        if (state == UI_STATE_LISTENING) lv_obj_clear_flag(s_wave[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_wave[i], LV_OBJ_FLAG_HIDDEN);
    }
    if (state == UI_STATE_SPEAKING) {
        subtitle_show(s_pending_subtitle);
    } else if (state == UI_STATE_IDLE && !lv_obj_has_flag(s_subtitle, LV_OBJ_FLAG_HIDDEN)) {
        lv_timer_reset(s_sub_hide_timer);       /* 说完再留 2s */
        lv_timer_resume(s_sub_hide_timer);
    } else if (state != UI_STATE_SPEAKING) {
        subtitle_fade_out();
    }
}

void ui_page_home_set_music(bool playing) { (void)playing; }

void ui_page_home_set_rms(int rms)
{
    s_rms = rms;
    ui_face_set_levels(s_face, s_rms, s_output_rms);
    if (s_state != UI_STATE_LISTENING) return;
    for (int i = 0; i < WAVE_COUNT; i++) {
        int weight = 55 + ((i * 23 + rms * 7) % 45);
        int h = 4 + rms * weight / 100 * 32 / 100;
        if (h > 36) h = 36;
        lv_obj_set_height(s_wave[i], h);
        lv_obj_set_y(s_wave[i], 224 - h);
    }
}

void ui_page_home_set_output_rms(int rms)
{
    s_output_rms = rms;
    ui_face_set_levels(s_face, s_rms, s_output_rms);
}

void ui_page_home_set_emotion(const char *emotion)
{
    ui_face_set_emotion(s_face, emotion);
}

void ui_page_home_set_online(bool online)
{
    ui_face_set_online(s_face, online);
}

void ui_page_home_set_subtitle(const char *text)
{
    strncpy(s_pending_subtitle, text ? text : "", sizeof(s_pending_subtitle) - 1);
    s_pending_subtitle[sizeof(s_pending_subtitle) - 1] = '\0';
    subtitle_show(s_pending_subtitle);
}
