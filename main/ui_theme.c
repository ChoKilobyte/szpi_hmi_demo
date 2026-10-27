#include "ui_theme.h"

#include <stdbool.h>
#include <time.h>

void ui_theme_init(void)
{
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, UI_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
}

/*---------------- 标准容器 ----------------*/

static void apply_surface(lv_obj_t *obj, lv_color_t color)
{
    lv_obj_set_style_bg_color(obj, color, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, UI_RADIUS_CARD, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
}

void ui_theme_apply_card(lv_obj_t *obj)
{
    apply_surface(obj, UI_COLOR_CARD);
}

void ui_theme_apply_row(lv_obj_t *obj)
{
    apply_surface(obj, UI_COLOR_ROW);
}

void ui_theme_apply_page(lv_obj_t *obj)
{
    lv_obj_set_style_bg_color(obj, UI_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
}

/*---------------- 控件 ----------------*/

void ui_theme_apply_slider(lv_obj_t *slider)
{
    lv_obj_set_style_bg_color(slider, UI_COLOR_TRACK, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_MAIN);

    lv_obj_set_style_bg_color(slider, UI_COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);

    lv_obj_set_style_bg_color(slider, UI_COLOR_ACCENT, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_border_width(slider, 0, LV_PART_KNOB);
    lv_obj_set_style_pad_all(slider, 3, LV_PART_KNOB);   /* 6px 条配 12px 旋钮 */
    lv_obj_set_style_shadow_width(slider, 0, 0);
    lv_obj_set_ext_click_area(slider, 4);   // 细条上下各外扩 4px，避免压到相邻按钮
}

void ui_theme_apply_switch(lv_obj_t *sw)
{
    lv_obj_set_style_bg_color(sw, UI_COLOR_CARD, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(sw, 0, LV_PART_MAIN);

    /* 选中：白色轨道 + 深色旋钮（参考项目「白=开启/强调」） */
    lv_obj_set_style_bg_color(sw, UI_COLOR_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(sw, UI_COLOR_TEXT_MUTED, LV_PART_KNOB);
    lv_obj_set_style_bg_color(sw, UI_COLOR_BG, LV_PART_KNOB | LV_STATE_CHECKED);
    lv_obj_set_style_shadow_width(sw, 0, 0);
}

void ui_theme_apply_btn(lv_obj_t *btn, bool primary)
{
    lv_obj_set_style_radius(btn, UI_RADIUS_BTN, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    if (primary) {
        lv_obj_set_style_bg_color(btn, UI_COLOR_ACCENT, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0xD6D6D6), LV_STATE_PRESSED);
    } else {
        lv_obj_set_style_bg_color(btn, UI_COLOR_CARD, 0);
        lv_obj_set_style_bg_color(btn, UI_COLOR_TRACK, LV_STATE_PRESSED);
    }
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
}

void ui_theme_apply_pill(lv_obj_t *btn, bool selected)
{
    lv_obj_set_style_radius(btn, UI_RADIUS_PILL, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, selected ? UI_COLOR_ACCENT : UI_COLOR_ROW, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(btn, selected ? UI_COLOR_ON_ACCENT : UI_COLOR_CAPTION, 0);
    lv_obj_set_style_bg_color(btn, selected ? lv_color_hex(0xD6D6D6) : UI_COLOR_TRACK,
                              LV_STATE_PRESSED);
}

/*---------------- 按压缩放回弹 ----------------*/
static void press_zoom_exec(void *obj, int32_t v)
{
    lv_obj_set_style_transform_zoom((lv_obj_t *)obj, (lv_coord_t)v, 0);
}

static void press_zoom_to(lv_obj_t *btn, int32_t to, uint32_t ms)
{
    lv_anim_del(btn, press_zoom_exec);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, btn);
    lv_anim_set_exec_cb(&a, press_zoom_exec);
    lv_anim_set_values(&a, lv_obj_get_style_transform_zoom(btn, 0), to);
    lv_anim_set_time(&a, ms);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

static void press_cb(lv_event_t *e)
{
    press_zoom_to(lv_event_get_target(e), 240, 90);
}

static void release_cb(lv_event_t *e)
{
    press_zoom_to(lv_event_get_target(e), 256, 160);
}

void ui_theme_add_press_bounce(lv_obj_t *btn)
{
    lv_obj_set_style_transform_pivot_x(btn, lv_obj_get_width(btn) / 2, 0);
    lv_obj_set_style_transform_pivot_y(btn, lv_obj_get_height(btn) / 2, 0);
    lv_obj_add_event_cb(btn, press_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(btn, release_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(btn, release_cb, LV_EVENT_PRESS_LOST, NULL);
}

/*---------------- 时钟：假时钟 / 真实时间二选一 ----------------
 * 上电是 10:23 自增的假时钟；SNTP 对时成功后 set_real(true)，
 * 之后 localtime() 输出本地时间（CST-8），两条路径格式一致，UI 无感切换。 */
static int s_hh = 10, s_mm = 23, s_ss = 0;
static bool s_real = false;

void ui_theme_clock_set_real(bool real)
{
    s_real = real;
}

bool ui_theme_clock_is_real(void)
{
    return s_real;
}

void ui_theme_clock_tick(void)
{
    if (s_real) return;   // 真实时间由 RTC 走，不需要自增
    if (++s_ss >= 60) {
        s_ss = 0;
        if (++s_mm >= 60) {
            s_mm = 0;
            s_hh = (s_hh + 1) % 24;
        }
    }
}

static bool clock_now(struct tm *out)
{
    time_t now = time(NULL);
    if (now < 1600000000L) return false;   // 系统时间还没被对过
    localtime_r(&now, out);
    return true;
}

void ui_theme_clock_str(char *buf, int buf_len)
{
    struct tm tm;
    if (s_real && clock_now(&tm)) {
        lv_snprintf(buf, buf_len, "%02d:%02d", tm.tm_hour, tm.tm_min);
        return;
    }
    lv_snprintf(buf, buf_len, "%02d:%02d", s_hh, s_mm);
}

/* 日期行：假数据固定「周四 10月16日」，对时后跟随真实日期 */
void ui_theme_clock_date_str(char *buf, int buf_len)
{
    static const char *const wd[] = { "周日", "周一", "周二", "周三", "周四", "周五", "周六" };
    struct tm tm;
    if (s_real && clock_now(&tm)) {
        lv_snprintf(buf, buf_len, "%s %d月%d日", wd[tm.tm_wday % 7],
                    tm.tm_mon + 1, tm.tm_mday);
        return;
    }
    lv_snprintf(buf, buf_len, "周四 10月16日");
}
