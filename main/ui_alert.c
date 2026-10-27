#include "ui_alert.h"
#include "ui_theme.h"
#include "ui_intent.h"

static lv_obj_t *s_alert = NULL;

static void dismiss_cb(lv_event_t *e)
{
    (void)e;
    intent_post(INTENT_ALERT_DISMISS, 0);   /* [知道了] → 路由器解除告警 */
}

/* 全屏遮罩 + 居中卡片：红色只留给警告图标，避免整屏高饱和色 */
void ui_alert_init(void)
{
    s_alert = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_alert, 320, 240);
    lv_obj_set_pos(s_alert, 0, 0);
    lv_obj_set_style_bg_color(s_alert, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_alert, LV_OPA_80, 0);
    lv_obj_set_style_radius(s_alert, 0, 0);
    lv_obj_set_style_border_width(s_alert, 0, 0);
    lv_obj_set_style_pad_all(s_alert, 0, 0);
    lv_obj_clear_flag(s_alert, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *card = lv_obj_create(s_alert);
    lv_obj_set_size(card, 288, 176);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(card, UI_COLOR_BG_DARK, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, UI_COLOR_ROW, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    /* 警告图标 */
    lv_obj_t *icon = lv_label_create(card);
    lv_label_set_text(icon, LV_SYMBOL_WARNING);
    lv_obj_set_style_text_font(icon, UI_FONT_NUM_L, 0);
    lv_obj_set_style_text_color(icon, UI_COLOR_ALERT, 0);
    lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 14);

    /* 标题 */
    lv_obj_t *title = lv_label_create(card);
    lv_label_set_text(title, "烟雾报警");
    lv_obj_set_style_text_font(title, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 56);

    /* 来源 + 时间 */
    lv_obj_t *sub = lv_label_create(card);
    lv_label_set_text(sub, "客厅 · 10:23:41");
    lv_obj_set_style_text_font(sub, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(sub, UI_COLOR_TEXT2, 0);
    lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 86);

    /* [知道了]：白底主按钮 */
    lv_obj_t *btn = lv_btn_create(card);
    lv_obj_set_size(btn, 140, 40);
    lv_obj_align(btn, LV_ALIGN_TOP_MID, 0, 120);
    ui_theme_apply_btn(btn, true);
    ui_theme_add_press_bounce(btn);
    lv_obj_add_event_cb(btn, dismiss_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lb = lv_label_create(btn);
    lv_label_set_text(lb, "知道了");
    lv_obj_set_style_text_font(lb, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(lb, UI_COLOR_ON_ACCENT, 0);
    lv_obj_center(lb);

    lv_obj_add_flag(s_alert, LV_OBJ_FLAG_HIDDEN);
}

void ui_alert_show(void)
{
    if (s_alert) {
        lv_obj_clear_flag(s_alert, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_alert);
    }
}

void ui_alert_hide(void)
{
    if (s_alert) {
        lv_obj_add_flag(s_alert, LV_OBJ_FLAG_HIDDEN);
    }
}
