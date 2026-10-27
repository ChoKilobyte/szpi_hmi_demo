#include "ui_effects.h"
#include "ui_theme.h"

/* 唤醒涟漪：绿环 0.6→1.6（90→240px）并淡出，总计 1s。 */
#define RIPPLE_START_D   90
#define RIPPLE_END_D     240
#define RIPPLE_TIME_MS   1000

static void ripple_exec(void *var, int32_t value)
{
    lv_obj_t *ring = (lv_obj_t *)var;
    lv_obj_set_size(ring, value, value);
    lv_obj_set_pos(ring, 160 - value / 2, 98 - value / 2);
}

static void ripple_opa_exec(void *var, int32_t value)
{
    lv_obj_set_style_border_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

static void ripple_ready(lv_anim_t *a)
{
    lv_obj_del((lv_obj_t *)a->var);
}

void ui_effects_wake_ripple(void)
{
    lv_obj_t *ring = lv_obj_create(lv_layer_top());
    lv_obj_set_size(ring, RIPPLE_START_D, RIPPLE_START_D);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ring, 3, 0);
    lv_obj_set_style_border_color(ring, UI_COLOR_LISTEN, 0);
    lv_obj_set_style_border_opa(ring, LV_OPA_70, 0);
    lv_obj_clear_flag(ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, ring);
    lv_anim_set_values(&a, RIPPLE_START_D, RIPPLE_END_D);
    lv_anim_set_time(&a, RIPPLE_TIME_MS);
    lv_anim_set_exec_cb(&a, ripple_exec);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_ready_cb(&a, ripple_ready);
    lv_anim_start(&a);

    lv_anim_t ao;
    lv_anim_init(&ao);
    lv_anim_set_var(&ao, ring);
    lv_anim_set_values(&ao, LV_OPA_70, LV_OPA_TRANSP);
    lv_anim_set_time(&ao, RIPPLE_TIME_MS);
    lv_anim_set_exec_cb(&ao, ripple_opa_exec);
    lv_anim_start(&ao);
}
