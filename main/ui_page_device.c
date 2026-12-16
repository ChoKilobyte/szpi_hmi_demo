#include "ui_page_device.h"

#include "ui_intent.h"
#include "ui_theme.h"

#define DEV_COUNT 4
#define ICON_PART_MAX 18
#define ICON_STROKE 3

typedef enum {
    ICON_PART_BG,
    ICON_PART_BORDER,
    ICON_PART_LINE,
} icon_part_type_t;

typedef struct {
    lv_obj_t *obj;
    icon_part_type_t type;
    lv_point_t pts[2];
} icon_part_t;

static lv_obj_t *s_card[DEV_COUNT];
static lv_obj_t *s_icon[DEV_COUNT];
static icon_part_t s_icon_part[DEV_COUNT][ICON_PART_MAX];
static int s_icon_part_count[DEV_COUNT];
static lv_obj_t *s_dot[DEV_COUNT];
static lv_obj_t *s_pending[DEV_COUNT];
static lv_obj_t *s_ack[DEV_COUNT];
static bool s_on[DEV_COUNT] = { true, false, true, false };
static bool s_present[DEV_COUNT] = { true, true, true, false };
static bool s_known[DEV_COUNT] = { true, true, true, false };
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
    bool on = s_known[id] && s_on[id];
    lv_color_t color = on ? lv_color_hex(0x2B2B33) : lv_color_hex(0xE6EAF0);
    lv_obj_set_style_bg_color(s_card[id], on ? lv_color_hex(0xFFF1E0) : lv_color_hex(0x232830), 0);
    for (int i = 0; i < s_icon_part_count[id]; i++) {
        icon_part_t *part = &s_icon_part[id][i];
        if (part->type == ICON_PART_BG) {
            lv_obj_set_style_bg_color(part->obj, color, 0);
        } else if (part->type == ICON_PART_BORDER) {
            lv_obj_set_style_border_color(part->obj, color, 0);
        } else {
            lv_obj_set_style_line_color(part->obj, color, 0);
        }
    }
    lv_obj_set_style_bg_color(s_dot[id], on ? UI_COLOR_LISTEN : UI_COLOR_TRACK, 0);
    lv_obj_set_style_shadow_color(s_dot[id], UI_COLOR_LISTEN, 0);
    lv_obj_set_style_shadow_width(s_dot[id], on ? 12 : 0, 0);
    lv_obj_set_style_shadow_opa(s_dot[id], on ? LV_OPA_60 : LV_OPA_TRANSP, 0);
}

static void icon_register(int id, lv_obj_t *obj, icon_part_type_t type)
{
    int count = s_icon_part_count[id];
    if (count >= ICON_PART_MAX) return;
    s_icon_part[id][count].obj = obj;
    s_icon_part[id][count].type = type;
    s_icon_part_count[id] = count + 1;
}

static lv_obj_t *icon_rect(int id, int x, int y, int w, int h, int radius, bool outline)
{
    lv_obj_t *obj = lv_obj_create(s_icon[id]);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_set_style_bg_opa(obj, outline ? LV_OPA_TRANSP : LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, outline ? ICON_STROKE : 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    icon_register(id, obj, outline ? ICON_PART_BORDER : ICON_PART_BG);
    return obj;
}

static void icon_line(int id, int x1, int y1, int x2, int y2, int width)
{
    int count = s_icon_part_count[id];
    if (count >= ICON_PART_MAX) return;
    int x = x1 < x2 ? x1 : x2;
    int y = y1 < y2 ? y1 : y2;
    icon_part_t *part = &s_icon_part[id][count];
    part->pts[0] = (lv_point_t){x1 - x + width, y1 - y + width};
    part->pts[1] = (lv_point_t){x2 - x + width, y2 - y + width};
    /* lv_line 只保存指针，点数组必须随图标部件持久存活。 */
    lv_obj_t *line = lv_line_create(s_icon[id]);
    lv_line_set_points(line, part->pts, 2);
    lv_obj_set_size(line, (x1 > x2 ? x1 - x2 : x2 - x1) + width * 2 + 1,
                    (y1 > y2 ? y1 - y2 : y2 - y1) + width * 2 + 1);
    lv_obj_set_pos(line, x - width, y - width);
    lv_obj_set_style_line_width(line, width, 0);
    lv_obj_set_style_line_rounded(line, true, 0);
    icon_register(id, line, ICON_PART_LINE);
}

static void icon_bulb(int id)
{
    icon_rect(id, 16, 5, 24, 25, LV_RADIUS_CIRCLE, true);
    icon_rect(id, 23, 29, 10, 10, 3, false);
    icon_rect(id, 20, 40, 16, 4, 2, false);
    icon_line(id, 28, 1, 28, 5, ICON_STROKE);
    icon_line(id, 7, 8, 12, 13, ICON_STROKE);
    icon_line(id, 44, 13, 49, 8, ICON_STROKE);
    icon_line(id, 6, 24, 12, 24, ICON_STROKE);
    icon_line(id, 44, 24, 50, 24, ICON_STROKE);
}

static void icon_snowflake(int id)
{
    /* 三条主枝 + 十条枝杈共 13 条线，点数组均由部件表持久持有。 */
    icon_line(id, 8, 28, 48, 28, ICON_STROKE);
    icon_line(id, 18, 11, 38, 45, ICON_STROKE);
    icon_line(id, 18, 45, 38, 11, ICON_STROKE);
    icon_line(id, 12, 22, 12, 34, ICON_STROKE);
    icon_line(id, 44, 22, 44, 34, ICON_STROKE);
    icon_line(id, 18, 19, 26, 15, ICON_STROKE);
    icon_line(id, 12, 15, 18, 23, ICON_STROKE);
    icon_line(id, 38, 37, 44, 41, ICON_STROKE);
    icon_line(id, 30, 41, 38, 33, ICON_STROKE);
    icon_line(id, 12, 41, 18, 33, ICON_STROKE);
    icon_line(id, 18, 37, 26, 41, ICON_STROKE);
    icon_line(id, 38, 23, 44, 15, ICON_STROKE);
    icon_line(id, 30, 15, 38, 19, ICON_STROKE);
}

static void icon_curtain(int id)
{
    icon_rect(id, 5, 5, 46, 4, 2, false);
    icon_rect(id, 3, 4, 4, 5, LV_RADIUS_CIRCLE, false);
    icon_rect(id, 49, 4, 4, 5, LV_RADIUS_CIRCLE, false);
    icon_rect(id, 9, 10, 16, 35, 4, true);
    icon_rect(id, 31, 10, 16, 35, 4, true);
    icon_line(id, 14, 11, 14, 44, ICON_STROKE);
    icon_line(id, 20, 11, 20, 44, ICON_STROKE);
    icon_line(id, 36, 11, 36, 44, ICON_STROKE);
    icon_line(id, 42, 11, 42, 44, ICON_STROKE);
    icon_rect(id, 8, 30, 18, 4, 1, false);
    icon_rect(id, 30, 30, 18, 4, 1, false);
}

static void icon_socket(int id)
{
    icon_rect(id, 8, 5, 40, 45, 10, true);
    icon_rect(id, 16, 15, 6, 15, 2, false);
    icon_rect(id, 34, 15, 6, 15, 2, false);
    icon_rect(id, 26, 33, 5, 8, 2, false);
    icon_rect(id, 21, 41, 14, 4, 2, false);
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

void ui_page_device_apply_snapshot(const home_snapshot_t *snap)
{
    if (snap == NULL) return;
    for (int i = 0; i < DEV_COUNT; i++) {
        if (i >= HOME_DEVICE_SLOTS || !snap->devices[i].present) {
            s_present[i] = false;
            s_known[i] = false;
            if (s_card[i]) lv_obj_add_flag(s_card[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        const home_device_t *d = &snap->devices[i];
        s_present[i] = true;
        s_known[i] = d->power_known;
        s_on[i] = d->power;
        if (s_card[i]) lv_obj_clear_flag(s_card[i], LV_OBJ_FLAG_HIDDEN);
        card_refresh(i);
        if (d->pending) {
            ui_page_device_show_spin(i);
        } else {
            lv_obj_add_flag(s_pending[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void ui_page_device_set_online(bool online)
{
    s_online = online;
    for (int i = 0; i < DEV_COUNT; i++) {
        lv_obj_set_style_opa(s_card[i], online ? LV_OPA_COVER : LV_OPA_60, 0);
        if (!online) lv_obj_add_flag(s_pending[i], LV_OBJ_FLAG_HIDDEN);
        if (!s_present[i]) lv_obj_add_flag(s_card[i], LV_OBJ_FLAG_HIDDEN);
    }
}

void ui_page_device_create(lv_obj_t *parent)
{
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

        s_icon[i] = lv_obj_create(s_card[i]);
        lv_obj_set_size(s_icon[i], 56, 56);
        lv_obj_align(s_icon[i], LV_ALIGN_CENTER, 0, -8);
        lv_obj_set_style_bg_opa(s_icon[i], LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(s_icon[i], 0, 0);
        lv_obj_set_style_pad_all(s_icon[i], 0, 0);
        lv_obj_clear_flag(s_icon[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        s_icon_part_count[i] = 0;
        if (i == 0) icon_bulb(i);
        else if (i == 1) icon_snowflake(i);
        else if (i == 2) icon_curtain(i);
        else icon_socket(i);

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
