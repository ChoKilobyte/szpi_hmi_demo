#include "ui_page_home.h"
#include "ui_theme.h"
#include "ui_intent.h"
#include "ui_mascot.h"

/* 中轴竖排：内容区 192px
 *   时钟 48 号单行 y=2..54，日期 18 号 y=38..60，
 *   看板娘 132×132 根容器 y=58..190（120px 头像居中，光晕 132/圆环 130）。
 * 日期与看板娘光晕只重叠 2px，文字不会压到图像。 */
#define HOME_MASCOT_Y   58

static lv_obj_t *s_clock = NULL;
static ui_state_t s_state = UI_STATE_IDLE;
static bool s_music = false;

static void clock_timer_cb(lv_timer_t *t)
{
    (void)t;
    char buf[8];
    ui_theme_clock_str(buf, sizeof(buf));
    lv_label_set_text(s_clock, buf);
}

static void date_timer_cb(lv_timer_t *t)
{
    lv_obj_t *label = (lv_obj_t *)t->user_data;   /* LVGL 8.3：用户数据在 timer 结构体里 */
    char buf[32];
    ui_theme_clock_date_str(buf, sizeof(buf));
    lv_label_set_text(label, buf);
}

void ui_page_home_create(lv_obj_t *parent)
{
    /* 大时钟：48 号单行，整行在中轴线上 */
    s_clock = lv_label_create(parent);
    lv_label_set_text(s_clock, "10:23");
    lv_obj_set_style_text_font(s_clock, UI_FONT_NUM_XL, 0);
    lv_obj_set_style_text_color(s_clock, UI_COLOR_TEXT, 0);
    lv_obj_set_pos(s_clock, 0, 2);
    lv_obj_set_width(s_clock, 320);
    lv_obj_set_style_text_align(s_clock, LV_TEXT_ALIGN_CENTER, 0);
    lv_timer_create(clock_timer_cb, 1000, NULL);

    /* 日期/星期居中 */
    lv_obj_t *date = lv_label_create(parent);
    lv_label_set_text(date, "周四 10月16日");
    lv_obj_set_style_text_font(date, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(date, UI_COLOR_CAPTION, 0);
    lv_obj_set_pos(date, 0, 38);
    lv_obj_set_width(date, 320);
    lv_obj_set_style_text_align(date, LV_TEXT_ALIGN_CENTER, 0);
    lv_timer_create(date_timer_cb, 1000, date);

    /* 看板娘：132px 根容器水平居中（x=94），120px 头像在容器内居中；
     * 点按由 ui_mascot 内部发 INTENT_PTT。 */
    lv_obj_t *mascot = ui_mascot_create(parent);
    lv_obj_set_pos(mascot, (320 - 132) / 2, HOME_MASCOT_Y);

    ui_mascot_set_state(s_state);
    ui_mascot_set_music(s_music);
}

void ui_page_home_set_state(ui_state_t state)
{
    s_state = state;
    ui_mascot_set_state(state);
}

void ui_page_home_set_music(bool playing)
{
    s_music = playing;
    ui_mascot_set_music(playing);
}

void ui_page_home_set_rms(int rms)
{
    ui_mascot_set_rms(rms);
}
