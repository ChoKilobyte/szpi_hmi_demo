#include "ui_screensaver.h"

#include "ui_face.h"
#include "ui_page_music.h"
#include "ui_quick_panel.h"
#include "ui_theme.h"

#define SCREENSAVER_IDLE_MS 30000

static lv_obj_t *s_layer;
static lv_obj_t *s_clock;
static lv_obj_t *s_date;
static lv_obj_t *s_face;
static uint32_t s_last_activity;
static ui_state_t s_state;
static bool s_active;

static void layer_opa_exec(void *var, int32_t value)
{
    lv_obj_set_style_bg_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

static void screensaver_touch_cb(lv_event_t *e)
{
    (void)e;
    ui_screensaver_activity();
}

void ui_screensaver_activity(void)
{
    s_last_activity = lv_tick_get();
    if (s_active) {
        s_active = false;
        lv_anim_del(s_layer, layer_opa_exec);
        lv_obj_add_flag(s_layer, LV_OBJ_FLAG_HIDDEN);
        intent_post(INTENT_SCREENSAVER_EXIT, 0);
    }
    ui_page_music_sync_visibility();
}

static void saver_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    ui_theme_clock_tick();
    char buf[24];
    ui_theme_clock_str(buf, sizeof(buf));
    lv_label_set_text(s_clock, buf);
    ui_theme_clock_date_str(buf, sizeof(buf));
    lv_label_set_text(s_date, buf);

    if (!s_active && !ui_quick_panel_is_visible() && s_state == UI_STATE_IDLE &&
        lv_tick_elaps(s_last_activity) >= SCREENSAVER_IDLE_MS) {
        s_active = true;
        ui_face_set_emotion(s_face, "sleepy");
        lv_obj_set_style_bg_opa(s_layer, LV_OPA_TRANSP, 0);
        lv_obj_clear_flag(s_layer, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_layer);
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, s_layer);
        lv_anim_set_values(&a, LV_OPA_TRANSP, LV_OPA_COVER);
        lv_anim_set_time(&a, 250);
        lv_anim_set_exec_cb(&a, layer_opa_exec);
        lv_anim_start(&a);
        intent_post(INTENT_SCREENSAVER_ENTER, 0);
        ui_page_music_sync_visibility();
    }
}

void ui_screensaver_set_state(ui_state_t state)
{
    s_state = state;
    if (state != UI_STATE_IDLE) ui_screensaver_activity();
}

void ui_screensaver_create(void)
{
    s_last_activity = lv_tick_get();
    s_layer = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_layer, 320, 240);
    lv_obj_set_pos(s_layer, 0, 0);
    lv_obj_set_style_bg_color(s_layer, lv_color_hex(0x0B0C0E), 0);
    lv_obj_set_style_bg_opa(s_layer, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_layer, 0, 0);
    lv_obj_set_style_border_width(s_layer, 0, 0);
    lv_obj_set_style_pad_all(s_layer, 0, 0);
    lv_obj_clear_flag(s_layer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_layer, screensaver_touch_cb, LV_EVENT_PRESSED, NULL);

    s_face = ui_face_create(s_layer, 64);
    lv_obj_set_pos(s_face, 120, 10);
    ui_face_set_emotion(s_face, "sleepy");

    s_clock = lv_label_create(s_layer);
    lv_obj_set_size(s_clock, 320, 70);
    lv_obj_set_pos(s_clock, 0, 92);
    lv_obj_set_style_text_font(s_clock, UI_FONT_NUM_XL, 0);
    lv_obj_set_style_text_color(s_clock, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_align(s_clock, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_clock, "10:23");

    s_date = lv_label_create(s_layer);
    lv_obj_set_size(s_date, 320, 28);
    lv_obj_set_pos(s_date, 0, 174);
    lv_obj_set_style_text_font(s_date, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(s_date, UI_COLOR_TEXT_MUTED, 0);
    lv_obj_set_style_text_align(s_date, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_add_flag(s_layer, LV_OBJ_FLAG_HIDDEN);
    lv_timer_create(saver_timer_cb, 1000, NULL);
}
