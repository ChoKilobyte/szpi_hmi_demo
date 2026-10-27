#include "ui_page_device.h"

#include "ui_intent.h"
#include "ui_theme.h"

#define DEV_COUNT 4

static lv_obj_t *s_card[DEV_COUNT];
static lv_obj_t *s_icon[DEV_COUNT];
static lv_obj_t *s_dot[DEV_COUNT];
static lv_obj_t *s_pending[DEV_COUNT];
static lv_obj_t *s_ack[DEV_COUNT];
static bool s_on[DEV_COUNT] = { true, false, true, false };
static bool s_online = true;

static void zoom_exec(void *var, int32_t value)
{
    lv_obj_set_style_transform_zoom((lv_obj_t *)var, (lv_coord_t)value, 0);
}

static void card_zoom(lv_obj_t *card, int from, int to, int duration)
{
    lv_anim_del(card, zoom_exec);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, card);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_time(&a, duration);
    lv_anim_set_exec_cb(&a, zoom_exec);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

static void ack_opa_exec(void *var, int32_t value)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

static void ack_fade_ready(lv_anim_t *a)
{
    lv_obj_add_flag((lv_obj_t *)a->var, LV_OBJ_FLAG_HIDDEN);
}

static void card_refresh(int id)
{
    lv_obj_set_style_bg_color(s_card[id], s_on[id] ? lv_color_hex(0xFFF1E0) : lv_color_hex(0x232830), 0);
    lv_obj_set_style_text_color(s_icon[id], s_on[id] ? lv_color_hex(0x2B2B33) : UI_COLOR_TEXT2, 0);
    lv_obj_set_style_bg_color(s_dot[id], s_on[id] ? UI_COLOR_LISTEN : UI_COLOR_TRACK, 0);
    lv_obj_set_style_shadow_color(s_dot[id], UI_COLOR_LISTEN, 0);
    lv_obj_set_style_shadow_width(s_dot[id], s_on[id] ? 12 : 0, 0);
    lv_obj_set_style_shadow_opa(s_dot[id], s_on[id] ? LV_OPA_60 : LV_OPA_TRANSP, 0);
}

static void card_event_cb(lv_event_t *e)
{
    int id = (int)(intptr_t)lv_event_get_user_data(e);
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        card_zoom(s_card[id], 256, 240, 80);       /* 94% / 80ms */
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        card_zoom(s_card[id], 240, 256, 140);
    } else if (code == LV_EVENT_CLICKED) {
        if (s_online) {
            intent_post(INTENT_DEVICE_TOGGLE, id); /* 成功状态等待后端 ACK */
        } else {
            ui_post_evt(UI_EVT_TOAST, 0, "离线不可用");
        }
    }
}

void ui_page_device_show_spin(int dev_id)
{
    if (dev_id < 0 || dev_id >= DEV_COUNT) return;
    lv_obj_clear_flag(s_pending[dev_id], LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_ack[dev_id], LV_OBJ_FLAG_HIDDEN);
}

void ui_page_device_ack(int dev_id)
{
    if (dev_id < 0 || dev_id >= DEV_COUNT) return;
    s_on[dev_id] = !s_on[dev_id];
    card_refresh(dev_id);
    lv_obj_add_flag(s_pending[dev_id], LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_ack[dev_id], LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_opa(s_ack[dev_id], LV_OPA_COVER, 0);
    lv_obj_move_foreground(s_ack[dev_id]);

    /* 勾形脉冲独立于点按缩放，明确表示“回执成功”。 */
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_ack[dev_id]);
    lv_anim_set_values(&a, LV_OPA_COVER, LV_OPA_TRANSP);
    lv_anim_set_time(&a, 600);
    lv_anim_set_exec_cb(&a, ack_opa_exec);
    lv_anim_set_ready_cb(&a, ack_fade_ready);
    lv_anim_start(&a);
}

void ui_page_device_set_online(bool online)
{
    s_online = online;
    for (int i = 0; i < DEV_COUNT; i++) {
        lv_obj_set_style_opa(s_card[i], online ? LV_OPA_COVER : LV_OPA_60, 0);
        if (!online) lv_obj_add_flag(s_pending[i], LV_OBJ_FLAG_HIDDEN);
    }
}

void ui_page_device_create(lv_obj_t *parent)
{
    static const char *const icons[DEV_COUNT] = {
        LV_SYMBOL_CHARGE, LV_SYMBOL_POWER, LV_SYMBOL_UP, LV_SYMBOL_EYE_OPEN,
    };
    for (int i = 0; i < DEV_COUNT; i++) {
        int col = i % 2, row = i / 2;
        s_card[i] = lv_btn_create(parent);
        /* 272px 安全区内容纳两列的最大等宽尺寸，列/行间距均为 8px。 */
        lv_obj_set_size(s_card[i], 132, 110);
        lv_obj_set_pos(s_card[i], col * 140, 6 + row * 118);
        lv_obj_set_style_radius(s_card[i], 18, 0);
        lv_obj_set_style_border_width(s_card[i], 0, 0);
        lv_obj_set_style_shadow_width(s_card[i], 0, 0);
        lv_obj_set_style_pad_all(s_card[i], 0, 0);
        lv_obj_clear_flag(s_card[i], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(s_card[i], card_event_cb, LV_EVENT_ALL, (void *)(intptr_t)i);

        s_icon[i] = lv_label_create(s_card[i]);
        lv_label_set_text(s_icon[i], icons[i]);
        lv_obj_set_style_text_font(s_icon[i], UI_FONT_NUM_L, 0);
        lv_obj_align(s_icon[i], LV_ALIGN_CENTER, 0, -8);

        s_dot[i] = lv_obj_create(s_card[i]);
        lv_obj_set_size(s_dot[i], 9, 9);
        lv_obj_align(s_dot[i], LV_ALIGN_BOTTOM_MID, 0, -14);
        lv_obj_set_style_radius(s_dot[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(s_dot[i], 0, 0);
        lv_obj_set_style_pad_all(s_dot[i], 0, 0);
        lv_obj_clear_flag(s_dot[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

        s_pending[i] = lv_spinner_create(s_card[i], 800, 60);
        lv_obj_set_size(s_pending[i], 24, 24);
        lv_obj_align(s_pending[i], LV_ALIGN_CENTER, 0, -8);
        lv_obj_set_style_arc_color(s_pending[i], UI_COLOR_LISTEN, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(s_pending[i], UI_COLOR_TRACK, LV_PART_MAIN);
        lv_obj_add_flag(s_pending[i], LV_OBJ_FLAG_HIDDEN);

        s_ack[i] = lv_label_create(s_card[i]);
        lv_label_set_text(s_ack[i], LV_SYMBOL_OK);
        lv_obj_set_style_text_font(s_ack[i], UI_FONT_NUM_L, 0);
        lv_obj_set_style_text_color(s_ack[i], UI_COLOR_LISTEN, 0);
        lv_obj_align(s_ack[i], LV_ALIGN_CENTER, 0, -8);
        lv_obj_add_flag(s_ack[i], LV_OBJ_FLAG_HIDDEN);
        card_refresh(i);
    }
    ui_page_device_set_online(s_online);
}
