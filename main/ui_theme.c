#include "ui_theme.h"

#include <stdbool.h>

void ui_theme_init(void)
{
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, UI_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
}

void ui_theme_apply_card(lv_obj_t *obj)
{
    lv_obj_set_style_bg_color(obj, UI_COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, UI_RADIUS_CARD, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
}

static bool s_real = false;

void ui_theme_clock_set_real(bool real)
{
    s_real = real;
}

bool ui_theme_clock_is_real(void)
{
    return s_real;
}
