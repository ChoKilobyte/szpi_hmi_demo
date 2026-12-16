#include "ui_alert.h"

#include "ui_face.h"
#include "ui_intent.h"
#include "ui_theme.h"

static lv_obj_t *s_alert;
static lv_obj_t *s_face;
static lv_obj_t *s_title;

static void dismiss_cb(lv_event_t *e)
{
    (void)e;
    intent_post(INTENT_ALERT_DISMISS, 0);
}

static void alert_opa_exec(void *var, int32_t value)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

static void border_opa_exec(void *var, int32_t value)
{
    lv_obj_set_style_border_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

void ui_alert_init(void)
{
    s_alert = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_alert, 320, 240);
    lv_obj_set_pos(s_alert, 0, 0);
    lv_obj_set_style_bg_color(s_alert, lv_color_hex(0xC0392B), 0);
    lv_obj_set_style_bg_opa(s_alert, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_alert, 0, 0);
    lv_obj_set_style_border_width(s_alert, 6, 0);
    lv_obj_set_style_border_color(s_alert, lv_color_hex(0xFF8A80), 0);
    lv_obj_set_style_pad_all(s_alert, 0, 0);
    lv_obj_clear_flag(s_alert, LV_OBJ_FLAG_SCROLLABLE);

    s_face = ui_face_create(s_alert, 80);
    lv_obj_set_pos(s_face, 112, 20);
    ui_face_set_emotion(s_face, "surprised");

    lv_obj_t *title = lv_label_create(s_alert);
    s_title = title;
    lv_obj_set_size(title, 320, 34);
    lv_obj_set_pos(title, 0, 122);
    lv_label_set_text(title, "烟雾报警");
    lv_obj_set_style_text_font(title, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *btn = lv_btn_create(s_alert);
    lv_obj_set_size(btn, 144, 48);
    lv_obj_set_pos(btn, 88, 174);
    lv_obj_set_style_bg_color(btn, UI_COLOR_TEXT, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 24, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, dismiss_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, "知道了");
    lv_obj_set_style_text_font(label, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(0xC0392B), 0);
    lv_obj_center(label);

    lv_obj_add_flag(s_alert, LV_OBJ_FLAG_HIDDEN);
}

void ui_alert_show(void)
{
    ui_alert_show_reason(NULL);
}

void ui_alert_show_reason(const char *reason)
{
    if (s_alert == NULL) return;
    if (s_title != NULL) {
        lv_label_set_text(s_title, (reason && reason[0]) ? reason : "烟雾报警");
    }
    lv_anim_del(s_alert, NULL);
    lv_obj_set_style_opa(s_alert, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(s_alert, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_alert);
    ui_face_set_voice_state(s_face, UI_STATE_ALERT);

    lv_anim_t fade;
    lv_anim_init(&fade);
    lv_anim_set_var(&fade, s_alert);
    lv_anim_set_values(&fade, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_time(&fade, 300);
    lv_anim_set_exec_cb(&fade, alert_opa_exec);
    lv_anim_start(&fade);

    lv_anim_t border;
    lv_anim_init(&border);
    lv_anim_set_var(&border, s_alert);
    lv_anim_set_values(&border, 60, 255);
    lv_anim_set_time(&border, 500);
    lv_anim_set_playback_time(&border, 500);
    lv_anim_set_repeat_count(&border, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_exec_cb(&border, border_opa_exec);
    lv_anim_start(&border);
}

void ui_alert_hide(void)
{
    if (s_alert == NULL) return;
    lv_anim_del(s_alert, NULL);
    lv_obj_add_flag(s_alert, LV_OBJ_FLAG_HIDDEN);
    ui_face_set_voice_state(s_face, UI_STATE_IDLE);
}
