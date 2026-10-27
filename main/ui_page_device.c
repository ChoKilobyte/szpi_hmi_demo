#include "ui_page_device.h"
#include "ui_theme.h"
#include "ui_intent.h"
#include "ui_toast.h"

#define DEV_COUNT 3

static const char *const s_dev_names[DEV_COUNT] = { "客厅灯", "空调", "窗帘" };

static lv_obj_t *s_switch[DEV_COUNT] = {0};
static lv_obj_t *s_spinner[DEV_COUNT] = {0};
static lv_obj_t *s_state_label[DEV_COUNT] = {0};
static bool s_dev_on[DEV_COUNT] = { true, false, true };   /* 假初始状态 */

void ui_page_device_show_spin(int dev_id)
{
    if (dev_id < 0 || dev_id >= DEV_COUNT) return;
    lv_obj_add_flag(s_switch[dev_id], LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_spinner[dev_id], LV_OBJ_FLAG_HIDDEN);
}

void ui_page_device_ack(int dev_id)
{
    if (dev_id < 0 || dev_id >= DEV_COUNT) return;
    s_dev_on[dev_id] = !s_dev_on[dev_id];
    lv_label_set_text(s_state_label[dev_id], s_dev_on[dev_id] ? "开" : "关");
    /* 白色=开启（参考项目的强调色约定），关闭降到弱化灰 */
    lv_obj_set_style_text_color(s_state_label[dev_id],
                                s_dev_on[dev_id] ? UI_COLOR_TEXT : UI_COLOR_TEXT_MUTED, 0);
    if (s_dev_on[dev_id]) {
        lv_obj_add_state(s_switch[dev_id], LV_STATE_CHECKED);
    } else {
        lv_obj_clear_state(s_switch[dev_id], LV_STATE_CHECKED);
    }
    lv_obj_clear_flag(s_switch[dev_id], LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_spinner[dev_id], LV_OBJ_FLAG_HIDDEN);

    /* 回执 Toast（如“客厅灯 已打开”） */
    char tip[48];
    lv_snprintf(tip, sizeof(tip), "%s %s", s_dev_names[dev_id], s_dev_on[dev_id] ? "开" : "关");
    ui_toast_show(tip);
}

/* 点开关 → 意图总线（路由器模拟 0.5s 回执后 ACK） */
static void switch_cb(lv_event_t *e)
{
    int id = (int)(intptr_t)lv_event_get_user_data(e);
    /* 先恢复原视觉状态，等 ACK 再真正翻转（状态以后端为准） */
    if (s_dev_on[id]) lv_obj_add_state(s_switch[id], LV_STATE_CHECKED);
    else              lv_obj_clear_state(s_switch[id], LV_STATE_CHECKED);
    intent_post(INTENT_DEVICE_TOGGLE, id);
}

static void device_row(lv_obj_t *parent, int y, int id)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, 296, 36);
    lv_obj_set_pos(row, 12, y);
    ui_theme_apply_row(row);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *name = lv_label_create(row);
    lv_label_set_text(name, s_dev_names[id]);
    lv_obj_set_style_text_font(name, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(name, UI_COLOR_TEXT, 0);
    lv_obj_set_pos(name, 12, 7);

    s_state_label[id] = lv_label_create(row);
    lv_label_set_text(s_state_label[id], s_dev_on[id] ? "开" : "关");
    lv_obj_set_style_text_font(s_state_label[id], UI_FONT_CN, 0);
    lv_obj_set_style_text_color(s_state_label[id],
                                s_dev_on[id] ? UI_COLOR_TEXT : UI_COLOR_TEXT_MUTED, 0);
    lv_obj_set_pos(s_state_label[id], 96, 7);

    s_switch[id] = lv_switch_create(row);
    lv_obj_set_size(s_switch[id], 42, 24);
    lv_obj_set_pos(s_switch[id], 242, 6);
    if (s_dev_on[id]) lv_obj_add_state(s_switch[id], LV_STATE_CHECKED);
    ui_theme_apply_switch(s_switch[id]);
    lv_obj_add_event_cb(s_switch[id], switch_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)id);

    s_spinner[id] = lv_spinner_create(row, 1000, 60);
    lv_obj_set_size(s_spinner[id], 20, 20);
    lv_obj_set_pos(s_spinner[id], 253, 8);
    lv_obj_set_style_arc_color(s_spinner[id], UI_COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_spinner[id], UI_COLOR_TRACK, LV_PART_MAIN);
    lv_obj_add_flag(s_spinner[id], LV_OBJ_FLAG_HIDDEN);
}

void ui_page_device_create(lv_obj_t *parent)
{
    for (int i = 0; i < DEV_COUNT; i++) {
        device_row(parent, i * 40, i);
    }

    /* 只保留一行数值汇总，删掉分组标题与语音引导长句 */
    lv_obj_t *env = lv_label_create(parent);
    lv_label_set_text(env, "24°C   55%   320lx");
    lv_obj_set_style_text_font(env, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(env, UI_COLOR_TEXT_MUTED, 0);
    lv_obj_set_width(env, 320);
    lv_obj_set_style_text_align(env, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(env, 0, 132);
}
