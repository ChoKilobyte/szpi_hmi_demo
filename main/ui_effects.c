#include "ui_effects.h"
#include "ui_theme.h"

/* 波纹参数：圆环直径 20 → 220，透明度 60% → 0，300ms */
#define RIPPLE_START_D   20
#define RIPPLE_END_D     220
#define RIPPLE_TIME_MS   300

typedef struct {
    lv_obj_t *ring;
    lv_anim_t a_size;
    lv_anim_t a_opa;
} ripple_ctx_t;

static void ripple_exec(void *var, int32_t v)
{
    lv_obj_t *ring = (lv_obj_t *)var;
    lv_obj_set_size(ring, v, v);
    lv_obj_align(ring, LV_ALIGN_BOTTOM_MID, 0, RIPPLE_END_D / 2 - v / 2 - 20);
}

static void ripple_opa_exec(void *var, int32_t v)
{
    lv_obj_set_style_bg_opa((lv_obj_t *)var, (lv_opa_t)v, 0);
    lv_obj_set_style_border_opa((lv_obj_t *)var, (lv_opa_t)v, 0);
}

static void ripple_ready(lv_anim_t *a)
{
    lv_obj_del((lv_obj_t *)a->var);   /* 动画播完删除圆环 */
}

void ui_effects_wake_ripple(void)
{
    lv_obj_t *ring = lv_obj_create(lv_layer_top());
    lv_obj_set_size(ring, RIPPLE_START_D, RIPPLE_START_D);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(ring, LV_OPA_20, 0);
    lv_obj_set_style_bg_color(ring, UI_COLOR_LISTEN, 0);
    lv_obj_set_style_border_width(ring, 3, 0);
    lv_obj_set_style_border_color(ring, UI_COLOR_LISTEN, 0);
    lv_obj_clear_flag(ring, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(ring, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(ring, LV_ALIGN_BOTTOM_MID, 0, -20);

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
    lv_anim_set_values(&ao, LV_OPA_60, LV_OPA_TRANSP);
    lv_anim_set_time(&ao, RIPPLE_TIME_MS);
    lv_anim_set_exec_cb(&ao, ripple_opa_exec);
    lv_anim_start(&ao);
}
