#include "ui_toast.h"
#include "ui_theme.h"

#include <string.h>
#include "esp_log.h"

#define TOAST_TAG "toast"

/* 硬性 2s 生命周期：从「本轮显示开始」计时，期间无论来多少事件都不续期。
 * 定时器常驻不删除（repeat_count 默认无限），到点后自己 pause；
 * 这样不会重演 repeat_count=1 触发一次就被 LVGL 删除、句柄悬空的老问题。 */
#define TOAST_LIFE_MS  2000
#define TOAST_FADE_MS  180
#define TOAST_TEXT_MAX 64

static lv_obj_t *s_toast = NULL;
static lv_obj_t *s_toast_label = NULL;
static lv_timer_t *s_hide_timer = NULL;
static char s_text[TOAST_TEXT_MAX];
static bool s_visible = false;
static bool s_fading = false;

/* 透明度动画回调（包一层以匹配 lv_anim_exec_xcb_t 签名） */
static void opa_anim_exec(void *var, int32_t v)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)v, 0);
}

static void fade_out_ready(lv_anim_t *a)
{
    lv_obj_add_flag((lv_obj_t *)a->var, LV_OBJ_FLAG_HIDDEN);
    s_visible = false;
    s_fading = false;
}

static void toast_fade_out(void)
{
    if (s_fading) return;
    s_fading = true;
    lv_anim_del(s_toast, opa_anim_exec);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_toast);
    lv_anim_set_values(&a, LV_OPA_COVER, LV_OPA_TRANSP);
    lv_anim_set_time(&a, TOAST_FADE_MS);
    lv_anim_set_exec_cb(&a, opa_anim_exec);
    lv_anim_set_ready_cb(&a, fade_out_ready);
    lv_anim_start(&a);
}

/* 2s 硬期限到：暂停自己（下次 show 再 resume），开始淡出 */
static void hide_timer_cb(lv_timer_t *t)
{
    lv_timer_pause(t);
    if (s_visible) {
        ESP_LOGI(TOAST_TAG, "auto-hide after %d ms (text=\"%s\")", TOAST_LIFE_MS, s_text);
        toast_fade_out();
    }
}

void ui_toast_init(void)
{
    s_toast = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_toast, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(s_toast, 280, 0);
    ui_theme_apply_card(s_toast);
    lv_obj_set_style_bg_color(s_toast, UI_COLOR_ROW, 0);
    lv_obj_set_style_radius(s_toast, UI_RADIUS_BTN, 0);
    lv_obj_set_style_pad_left(s_toast, 14, 0);
    lv_obj_set_style_pad_right(s_toast, 14, 0);
    lv_obj_set_style_pad_top(s_toast, 9, 0);
    lv_obj_set_style_pad_bottom(s_toast, 9, 0);
    lv_obj_clear_flag(s_toast, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_toast, LV_OBJ_FLAG_CLICKABLE);   /* 不挡触摸 */

    s_toast_label = lv_label_create(s_toast);
    lv_obj_set_style_text_font(s_toast_label, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(s_toast_label, UI_COLOR_TEXT, 0);

    lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);

    s_text[0] = '\0';
    s_hide_timer = lv_timer_create(hide_timer_cb, TOAST_LIFE_MS, NULL);
    lv_timer_pause(s_hide_timer);
}

void ui_toast_show(const char *text)
{
    if (s_toast == NULL || text == NULL || text[0] == '\0') return;

    bool same = (strncmp(text, s_text, sizeof(s_text) - 1) == 0);
    /* 同类提示正在显示（且没在淡出）：直接忽略 —— 去重且不续期 */
    if (s_visible && !s_fading && same) return;

    strncpy(s_text, text, sizeof(s_text) - 1);
    s_text[sizeof(s_text) - 1] = '\0';

    /* 显示期间只换文案，不重置 2s 期限；只有「从隐藏/淡出中来」才开启新一轮 */
    bool restart = (!s_visible || s_fading);

    lv_anim_del(s_toast, opa_anim_exec);   /* 取消可能残留的淡出/淡入 */
    lv_obj_set_style_opa(s_toast, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_toast, LV_OBJ_FLAG_HIDDEN);

    lv_label_set_text(s_toast_label, s_text);
    lv_obj_update_layout(s_toast_label);
    lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -32);
    lv_obj_move_foreground(s_toast);

    s_visible = true;
    s_fading = false;

    if (restart) {
        ESP_LOGI(TOAST_TAG, "show \"%s\" (new %d ms)", s_text, TOAST_LIFE_MS);
        lv_timer_reset(s_hide_timer);
        lv_timer_resume(s_hide_timer);
    } else {
        ESP_LOGI(TOAST_TAG, "show \"%s\" (keep deadline)", s_text);
    }
}
