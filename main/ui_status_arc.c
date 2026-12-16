#include "ui_status_arc.h"

#include "ui_theme.h"

#define STATUS_BAR_H        4
#define STATUS_TIMER_MS     60
#define RECOVERY_FLASH_MS   600

static lv_obj_t *s_bar;
static lv_timer_t *s_timer;
static ui_state_t s_state = UI_STATE_IDLE;
static int s_mic_rms;
static int s_output_rms;
static bool s_online = true;
static bool s_display_off;
static bool s_recovery_flash;
static uint32_t s_recovery_tick;

static lv_color_t status_color(void)
{
    if (s_recovery_flash) return UI_COLOR_LISTEN;
    switch (s_state) {
    case UI_STATE_LISTENING: return UI_COLOR_LISTEN;
    case UI_STATE_THINKING:  return UI_COLOR_THINK;
    case UI_STATE_SPEAKING:  return lv_color_hex(0x7EC8FF);
    case UI_STATE_ALERT:     return UI_COLOR_ALERT;
    default:                 return UI_COLOR_TRACK;
    }
}

static void status_timer_sync(void)
{
    if (s_timer == NULL) return;
    bool animated = !s_display_off && s_online &&
                    (s_recovery_flash || s_state == UI_STATE_THINKING || s_state == UI_STATE_ALERT);
    if (animated) lv_timer_resume(s_timer);
    else lv_timer_pause(s_timer);
}

static void status_render(void)
{
    if (s_bar == NULL) return;
    uint32_t now_ms = lv_tick_get();
    if (s_recovery_flash && lv_tick_elaps(s_recovery_tick) >= RECOVERY_FLASH_MS) {
        s_recovery_flash = false;
    }

    int opa = LV_OPA_TRANSP;
    if (s_online && !s_display_off) {
        if (s_recovery_flash) {
            int elapsed = (int)lv_tick_elaps(s_recovery_tick);
            opa = LV_OPA_COVER - elapsed * 135 / RECOVERY_FLASH_MS;
        } else {
            switch (s_state) {
            case UI_STATE_LISTENING:
                opa = 110 + s_mic_rms * 145 / 100;
                break;
            case UI_STATE_THINKING:
                /* 思考呼吸只改透明度，4px 高度始终不变。 */
                opa = 105 + (lv_trigo_sin((now_ms * 360 / 1200) % 360) + 32768) * 125 / 65536;
                break;
            case UI_STATE_SPEAKING:
                opa = 120 + s_output_rms * 135 / 100;
                break;
            case UI_STATE_ALERT:
                opa = 150 + (lv_trigo_sin((now_ms * 360 / 700) % 360) + 32768) * 100 / 65536;
                break;
            default:
                opa = 140;
                break;
            }
        }
    }
    lv_obj_set_style_bg_color(s_bar, status_color(), 0);
    lv_obj_set_style_bg_opa(s_bar, (lv_opa_t)opa, 0);
}

static void status_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    status_render();
    status_timer_sync();
}

void ui_status_arc_create(void)
{
    if (s_bar != NULL) return;
    s_bar = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_bar, 320, STATUS_BAR_H);
    lv_obj_set_pos(s_bar, 0, 240 - STATUS_BAR_H);
    lv_obj_set_style_radius(s_bar, 0, 0);
    lv_obj_set_style_border_width(s_bar, 0, 0);
    lv_obj_set_style_pad_all(s_bar, 0, 0);
    lv_obj_clear_flag(s_bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    s_timer = lv_timer_create(status_timer_cb, STATUS_TIMER_MS, NULL);
    status_render();
    status_timer_sync();
}

void ui_status_arc_set_visible(bool visible)
{
    if (s_bar == NULL) return;
    if (visible) lv_obj_clear_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_bar, LV_OBJ_FLAG_HIDDEN);
}

void ui_status_arc_set_state(ui_state_t state)
{
    s_state = state;
    status_render();
    status_timer_sync();
}

void ui_status_arc_set_levels(int mic_rms, int output_rms)
{
    if (mic_rms >= 0) s_mic_rms = mic_rms > 100 ? 100 : mic_rms;
    if (output_rms >= 0) s_output_rms = output_rms > 100 ? 100 : output_rms;
    if (s_state == UI_STATE_LISTENING || s_state == UI_STATE_SPEAKING) status_render();
}

void ui_status_arc_set_online(bool online)
{
    if (s_online == online) return;
    s_online = online;
    s_recovery_flash = online;
    if (online) s_recovery_tick = lv_tick_get();
    status_render();
    status_timer_sync();
}

void ui_status_arc_set_display_off(bool off)
{
    s_display_off = off;
    status_render();
    status_timer_sync();
}
