#include "ui_pages.h"

#include <stdlib.h>

#include "ui_page_device.h"
#include "ui_page_home.h"
#include "ui_page_music.h"
#include "ui_screensaver.h"
#include "ui_theme.h"

#define PAGE_H             240
#define DIRECTION_LOCK_PX  12
#define PAGE_FLING_PX      72
#define FLING_VELOCITY     0.6f
#define EDGE_MAX_PX        8
#define PAGE_ANIM_MS       220
#define EDGE_ANIM_MS       160

static lv_obj_t *s_view;
static lv_obj_t *s_pages[UI_PAGE_COUNT];
static lv_obj_t *s_dots[UI_PAGE_COUNT];
static int s_cur_page;
static int s_offset;
static bool s_pressed;
static bool s_dragging;
static int s_drag_base;
static lv_point_t s_start;
static lv_point_t s_last;
static lv_point_t s_velocity_ref;
static uint32_t s_velocity_ref_tick;

static void pages_apply_offset(int offset)
{
    s_offset = offset;
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        lv_obj_set_y(s_pages[i], i * PAGE_H + s_offset);
    }
}

static void dots_refresh(void)
{
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        lv_obj_set_height(s_dots[i], i == s_cur_page ? 20 : 7);
        lv_obj_set_style_bg_color(s_dots[i], i == s_cur_page ? UI_COLOR_TEXT : UI_COLOR_TRACK, 0);
        lv_obj_center(s_dots[i]);
    }
}

static void page_anim_ready(lv_anim_t *a)
{
    (void)a;
    pages_apply_offset(-s_cur_page * PAGE_H);
}

static void page_offset_exec(void *var, int32_t value)
{
    (void)var;
    pages_apply_offset(value);
}

static void page_scroll_to(int offset, int duration)
{
    lv_anim_del(s_view, page_offset_exec);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_view);
    lv_anim_set_values(&a, s_offset, offset);
    lv_anim_set_time(&a, duration);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, page_offset_exec);
    lv_anim_set_ready_cb(&a, page_anim_ready);
    lv_anim_start(&a);
}

static void pager_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if (code == LV_EVENT_PRESSED) {
        ui_screensaver_activity();
        s_drag_base = s_offset;                 /* 从转场的当前位置接管 */
        lv_anim_del(s_view, page_offset_exec);   /* 从当前位置接管转场 */
        s_pressed = true;
        s_dragging = false;
        if (indev) {
            lv_indev_get_point(indev, &s_start);
            s_last = s_start;
            s_velocity_ref = s_start;
            s_velocity_ref_tick = lv_tick_get();
        }
        return;
    }
    if (!s_pressed || indev == NULL) return;

    if (code == LV_EVENT_PRESSING) {
        lv_point_t point;
        lv_indev_get_point(indev, &point);
        int dx = point.x - s_start.x;
        int dy = point.y - s_start.y;
        if (!s_dragging && abs(dy) > DIRECTION_LOCK_PX && abs(dy) > abs(dx) * 6 / 5) {
            s_dragging = true;
        }
        if (s_dragging) {
            if ((s_cur_page == 0 && dy > 0) || (s_cur_page == UI_PAGE_COUNT - 1 && dy < 0)) {
                dy = dy / 4;                      /* 边界阻尼 0.25 */
                if (dy > EDGE_MAX_PX) dy = EDGE_MAX_PX;
                if (dy < -EDGE_MAX_PX) dy = -EDGE_MAX_PX;
            }
            pages_apply_offset(s_drag_base + dy);           /* 非边界 1:1 跟手 */
        }
        uint32_t now = lv_tick_get();
        if (now - s_velocity_ref_tick >= 80) {
            s_velocity_ref = s_last;
            s_velocity_ref_tick = now;
        }
        s_last = point;
        return;
    }

    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (s_dragging) {
            int drag = s_offset - s_drag_base;      /* 相对按下位置的实际拖动增量 */
            uint32_t now = lv_tick_get();
            uint32_t dt = now - s_velocity_ref_tick;
            float velocity = dt ? (float)(s_last.y - s_velocity_ref.y) / (float)dt : 0.0f;
            int target = s_cur_page;
            if ((drag < -PAGE_FLING_PX || velocity < -FLING_VELOCITY) && s_cur_page < UI_PAGE_COUNT - 1) {
                target++;
            } else if ((drag > PAGE_FLING_PX || velocity > FLING_VELOCITY) && s_cur_page > 0) {
                target--;
            }
            bool edge = target == s_cur_page &&
                        ((s_cur_page == 0 && drag > 0) || (s_cur_page == UI_PAGE_COUNT - 1 && drag < 0));
            s_cur_page = target;
            dots_refresh();
            page_scroll_to(-target * PAGE_H, edge ? EDGE_ANIM_MS : PAGE_ANIM_MS);
        } else if (s_offset != -s_cur_page * PAGE_H) {
            /* 转场中只是点按，未形成拖动：补回目标页，不能停在半页。 */
            page_scroll_to(-s_cur_page * PAGE_H, PAGE_ANIM_MS);
        }
        s_pressed = false;
        s_dragging = false;
    }
}

static void dot_click_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    ui_screensaver_activity();
    ui_pages_goto(idx, true);
}

void ui_pages_goto(int idx, bool anim)
{
    if (s_view == NULL || idx < 0 || idx >= UI_PAGE_COUNT) return;
    s_pressed = false;
    s_dragging = false;
    s_cur_page = idx;
    dots_refresh();
    if (anim) page_scroll_to(-idx * PAGE_H, PAGE_ANIM_MS);
    else {
        lv_anim_del(s_view, page_offset_exec);
        pages_apply_offset(-idx * PAGE_H);
    }
}

int ui_pages_current(void)
{
    return s_cur_page;
}

void ui_pages_test_wrap(int to_last)
{
    ui_pages_goto(to_last ? 0 : UI_PAGE_COUNT - 1, false);
    pages_apply_offset(-s_cur_page * PAGE_H + (to_last ? EDGE_MAX_PX : -EDGE_MAX_PX));
    page_scroll_to(-s_cur_page * PAGE_H, EDGE_ANIM_MS);
}

static void bubble_events_recursive(lv_obj_t *obj)
{
    uint32_t count = lv_obj_get_child_cnt(obj);
    for (uint32_t i = 0; i < count; i++) {
        lv_obj_t *child = lv_obj_get_child(obj, i);
        lv_obj_add_flag(child, LV_OBJ_FLAG_EVENT_BUBBLE);
        bubble_events_recursive(child);
    }
}

static void guide_return_ready(lv_anim_t *a)
{
    (void)a;
    page_scroll_to(0, 300);
}

static void first_guide(void)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_view);
    lv_anim_set_values(&a, 0, -24);
    lv_anim_set_time(&a, 300);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_set_exec_cb(&a, page_offset_exec);
    lv_anim_set_ready_cb(&a, guide_return_ready);
    lv_anim_start(&a);
}

void ui_pages_create(lv_obj_t *parent)
{
    s_view = lv_obj_create(parent);
    lv_obj_set_size(s_view, 320, 240);
    lv_obj_set_pos(s_view, 0, 0);
    lv_obj_set_style_bg_color(s_view, UI_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(s_view, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_view, 0, 0);
    lv_obj_set_style_radius(s_view, 0, 0);
    lv_obj_set_style_pad_all(s_view, 0, 0);
    lv_obj_clear_flag(s_view, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_view, pager_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_view, pager_event_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_view, pager_event_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_view, pager_event_cb, LV_EVENT_PRESS_LOST, NULL);

    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        s_pages[i] = lv_obj_create(s_view);
        lv_obj_set_size(s_pages[i], 320, PAGE_H);
        lv_obj_set_pos(s_pages[i], 0, i * PAGE_H);
        lv_obj_set_style_bg_color(s_pages[i], UI_COLOR_BG, 0);
        lv_obj_set_style_bg_opa(s_pages[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_pages[i], 0, 0);
        lv_obj_set_style_radius(s_pages[i], 0, 0);
        lv_obj_set_style_pad_all(s_pages[i], 0, 0);
        lv_obj_clear_flag(s_pages[i], LV_OBJ_FLAG_SCROLLABLE);
        if (i == UI_PAGE_HOME) ui_page_home_create(s_pages[i]);
        if (i == UI_PAGE_MUSIC) ui_page_music_create(s_pages[i]);
        if (i == UI_PAGE_DEVICE) ui_page_device_create(s_pages[i]);
    }
    bubble_events_recursive(s_view);

    /* 页点放 layer_top：44×44 最小热区；设备卡右缘止于 272，不与热区重叠。 */
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        lv_obj_t *hit = lv_obj_create(lv_layer_top());
        lv_obj_set_size(hit, 44, 44);
        lv_obj_set_pos(hit, 276, 74 + i * 46);
        lv_obj_set_style_bg_opa(hit, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(hit, 0, 0);
        lv_obj_set_style_pad_all(hit, 0, 0);
        lv_obj_clear_flag(hit, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(hit, dot_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        s_dots[i] = lv_obj_create(hit);
        lv_obj_set_size(s_dots[i], 6, i == 0 ? 20 : 7);
        lv_obj_set_style_radius(s_dots[i], 3, 0);
        lv_obj_set_style_border_width(s_dots[i], 0, 0);
        lv_obj_set_style_pad_all(s_dots[i], 0, 0);
        lv_obj_clear_flag(s_dots[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_center(s_dots[i]);
    }
    s_cur_page = UI_PAGE_HOME;
    pages_apply_offset(0);
    dots_refresh();
    first_guide();
}
