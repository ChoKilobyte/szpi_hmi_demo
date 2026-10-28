#include "ui_quick_panel.h"

#include "ui_intent.h"
#include "ui_screensaver.h"
#include "ui_theme.h"

#define PANEL_LONG_PRESS_MS 600
#define DRAG_BRIGHTNESS     0x01
#define DRAG_VOLUME         0x02

static lv_obj_t *s_backdrop;
static lv_obj_t *s_brightness_slider;
static lv_obj_t *s_volume_slider;
static lv_obj_t *s_brightness_value;
static lv_obj_t *s_volume_value;
static int s_brightness = 100;
static int s_volume = 70;
static uint8_t s_dragging;
static bool s_syncing;
static uint32_t s_press_start;
static bool s_long_fired;

static void update_value_labels(void)
{
    lv_label_set_text_fmt(s_brightness_value, "%d%%", s_brightness);
    lv_label_set_text_fmt(s_volume_value, "%d%%", s_volume);
}

void ui_quick_panel_close(void)
{
    if (s_backdrop == NULL) return;
    lv_obj_add_flag(s_backdrop, LV_OBJ_FLAG_HIDDEN);
    s_dragging = 0;
}

bool ui_quick_panel_is_visible(void)
{
    return s_backdrop && !lv_obj_has_flag(s_backdrop, LV_OBJ_FLAG_HIDDEN);
}

static void open_internal(bool focus_volume)
{
    if (s_backdrop == NULL) return;
    ui_screensaver_activity();
    s_dragging = 0;

    /* 打开时以路由器同步来的缓存为初值，不在控件里另存一套状态。 */
    s_syncing = true;
    lv_slider_set_value(s_brightness_slider, s_brightness, LV_ANIM_OFF);
    lv_slider_set_value(s_volume_slider, s_volume, LV_ANIM_OFF);
    s_syncing = false;
    update_value_labels();

    lv_obj_clear_state(s_brightness_slider, LV_STATE_FOCUSED);
    lv_obj_clear_state(s_volume_slider, LV_STATE_FOCUSED);
    lv_obj_add_state(focus_volume ? s_volume_slider : s_brightness_slider, LV_STATE_FOCUSED);
    lv_obj_clear_flag(s_backdrop, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_backdrop);
}

void ui_quick_panel_open(void)
{
    open_internal(false);
}

void ui_quick_panel_open_volume(void)
{
    open_internal(true);
}

void ui_quick_panel_set_brightness(int value)
{
    if (value < 10) value = 10;
    if (value > 100) value = 100;
    s_brightness = value;
    if (s_brightness_value) update_value_labels();
    if (s_brightness_slider && !(s_dragging & DRAG_BRIGHTNESS)) {
        s_syncing = true;
        lv_slider_set_value(s_brightness_slider, value, LV_ANIM_OFF);
        s_syncing = false;
    }
}

void ui_quick_panel_set_volume(int value)
{
    if (value < 0) value = 0;
    if (value > 100) value = 100;
    s_volume = value;
    if (s_volume_value) update_value_labels();
    /* 本机拖动与远端音量事件并发时，不回写正在拖动的滑条。 */
    if (s_volume_slider && !(s_dragging & DRAG_VOLUME)) {
        s_syncing = true;
        lv_slider_set_value(s_volume_slider, value, LV_ANIM_OFF);
        s_syncing = false;
    }
}

static void slider_event_cb(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    lv_event_code_t code = lv_event_get_code(e);
    uint8_t drag = slider == s_brightness_slider ? DRAG_BRIGHTNESS : DRAG_VOLUME;

    if (code == LV_EVENT_PRESSED) {
        s_dragging |= drag;
        ui_screensaver_activity();
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_dragging &= ~drag;
        ui_screensaver_activity();
    } else if (code == LV_EVENT_VALUE_CHANGED && !s_syncing) {
        int value = lv_slider_get_value(slider);
        ui_screensaver_activity();
        intent_post(drag == DRAG_BRIGHTNESS ? INTENT_BRIGHTNESS_SET : INTENT_VOL_SET, value);
    }
}

static void backdrop_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_press_start = lv_tick_get();
        s_long_fired = false;
        ui_screensaver_activity();
    } else if (code == LV_EVENT_CLICKED) {
        ui_screensaver_activity();
        ui_quick_panel_close();
    } else if ((code == LV_EVENT_LONG_PRESSED || code == LV_EVENT_LONG_PRESSED_REPEAT) &&
               !s_long_fired && lv_tick_elaps(s_press_start) >= PANEL_LONG_PRESS_MS) {
        s_long_fired = true;
        ui_quick_panel_close();
    }
}

static void card_press_cb(lv_event_t *e)
{
    (void)e;
    ui_screensaver_activity();
}

static void make_row_label(lv_obj_t *parent, const char *text, int y)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_pos(label, 16, y);
    lv_obj_set_style_text_font(label, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(label, UI_COLOR_TEXT2, 0);
    lv_label_set_text(label, text);
}

static lv_obj_t *make_value_label(lv_obj_t *parent, int y)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_size(label, 64, 20);
    lv_obj_set_pos(label, 180, y + 1);
    lv_obj_set_style_text_font(label, UI_FONT_NUM_XS, 0);
    lv_obj_set_style_text_color(label, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_RIGHT, 0);
    return label;
}

static lv_obj_t *make_slider(lv_obj_t *parent, int y, int min, int max, int value)
{
    lv_obj_t *slider = lv_slider_create(parent);
    lv_obj_set_size(slider, 240, 6);
    lv_obj_set_pos(slider, 20, y);
    lv_slider_set_range(slider, min, max);
    lv_slider_set_value(slider, value, LV_ANIM_OFF);
    ui_theme_apply_slider(slider);
    lv_obj_add_event_cb(slider, slider_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(slider, slider_event_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(slider, slider_event_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(slider, slider_event_cb, LV_EVENT_VALUE_CHANGED, NULL);
    return slider;
}

void ui_quick_panel_init(void)
{
    s_backdrop = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_backdrop, 320, 240);
    lv_obj_set_pos(s_backdrop, 0, 0);
    lv_obj_set_style_bg_color(s_backdrop, UI_COLOR_BG_DARK, 0);
    lv_obj_set_style_bg_opa(s_backdrop, LV_OPA_70, 0);
    lv_obj_set_style_border_width(s_backdrop, 0, 0);
    lv_obj_set_style_radius(s_backdrop, 0, 0);
    lv_obj_set_style_pad_all(s_backdrop, 0, 0);
    lv_obj_clear_flag(s_backdrop, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_backdrop, backdrop_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_backdrop, backdrop_event_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_backdrop, backdrop_event_cb, LV_EVENT_LONG_PRESSED, NULL);
    lv_obj_add_event_cb(s_backdrop, backdrop_event_cb, LV_EVENT_LONG_PRESSED_REPEAT, NULL);

    lv_obj_t *card = lv_obj_create(s_backdrop);
    lv_obj_set_size(card, 280, 204);
    lv_obj_set_pos(card, 20, 18);
    ui_theme_apply_card(card);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(card, card_press_cb, LV_EVENT_PRESSED, NULL);

    lv_obj_t *title = lv_label_create(card);
    lv_obj_set_pos(title, 16, 10);
    lv_obj_set_style_text_font(title, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(title, UI_COLOR_TEXT, 0);
    lv_label_set_text(title, "快捷设置");

    make_row_label(card, "亮度", 48);
    s_brightness_value = make_value_label(card, 48);
    s_brightness_slider = make_slider(card, 77, 10, 100, s_brightness);

    make_row_label(card, "音量", 103);
    s_volume_value = make_value_label(card, 103);
    s_volume_slider = make_slider(card, 132, 0, 100, s_volume);

    lv_obj_t *hint = lv_label_create(card);
    lv_obj_set_size(hint, 280, 22);
    lv_obj_set_pos(hint, 0, 172);
    lv_obj_set_style_text_font(hint, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(hint, UI_COLOR_TEXT_MUTED, 0);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(hint, "点击面板外关闭");

    update_value_labels();
    lv_obj_add_flag(s_backdrop, LV_OBJ_FLAG_HIDDEN);
}
