#include "ui_pages.h"
#include "ui_theme.h"
#include "ui_page_home.h"
#include "ui_page_chat.h"
#include "ui_page_music.h"
#include "ui_page_device.h"
#include "ui_page_settings.h"

#include "esp_log.h"

/* 纵向五页：每页 320×192，页间吸附。
 * 循环：第一页继续下拉 / 最后一页继续上推时，LVGL 的弹性滚动会把内容拉出边界；
 * 在 SCROLL_END 里检测越界量，用「临时搬一页 + 滑动一页高度」完成 wrap，
 * 动画结束时把页位恢复成正常坐标并直接改 scroll_y，视觉上无跳变。 */

#define PAGE_H        UI_CONTENT_H          /* 192 */
#define PAGE_LAST     (UI_PAGE_COUNT - 1)
#define WRAP_EDGE     12                    /* 越界超过 12px 视为「继续滑」 */

static lv_obj_t *s_cont = NULL;                 // 五页滑动容器
static lv_obj_t *s_pages[UI_PAGE_COUNT] = {0};  // 五个页面（wrap 时要临时搬位）
static lv_obj_t *s_dots[UI_PAGE_COUNT] = {0};   // 页点
static volatile int s_cur_page = UI_PAGE_HOME;

/* 0=空闲，1=wrap 动画中，2=wrap 收尾（此期间的 SCROLL_END 只做保护） */
static int s_wrap_phase = 0;
static bool s_wrap_to_last = false;

int ui_pages_current(void)
{
    return s_cur_page;
}

static int page_y(int idx)
{
    return idx * PAGE_H;
}

/* 页点：当前页白色，其余 #484848（与滑条槽同层级，不抢内容） */
static void dots_refresh(void)
{
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        if (s_dots[i]) {
            lv_obj_set_style_bg_color(s_dots[i],
                i == s_cur_page ? UI_COLOR_TEXT : UI_COLOR_TRACK, 0);
        }
    }
}

/* 把 wrap 期间临时搬动的两页放回正常坐标（只在内存里改，不触发刷新） */
static void pages_restore(void)
{
    if (s_pages[0]) {
        lv_obj_set_y(s_pages[0], page_y(0));
    }
    if (s_pages[PAGE_LAST]) {
        lv_obj_set_y(s_pages[PAGE_LAST], page_y(PAGE_LAST));
    }
}

static void wrap_finish(void)
{
    s_wrap_phase = 2;

    lv_obj_t *moved = s_wrap_to_last ? s_pages[PAGE_LAST] : s_pages[0];
    lv_area_t before;
    lv_obj_get_coords(moved, &before);
    int scroll_before = lv_obj_get_scroll_y(s_cont);

    if (s_wrap_to_last) {
        /* 动画结束时 scroll_y = -PAGE_H，page4 屏幕 y=0；恢复页位 + 落到 768 后仍是 y=0 */
        lv_obj_set_y(s_pages[PAGE_LAST], page_y(PAGE_LAST));
        lv_obj_scroll_to_y(s_cont, page_y(PAGE_LAST), LV_ANIM_OFF);
        s_cur_page = PAGE_LAST;
    } else {
        /* 动画结束时 scroll_y = 768+192，page0 屏幕 y=0；恢复页位 + 回到 0 后仍是 y=0 */
        lv_obj_set_y(s_pages[0], page_y(0));
        lv_obj_scroll_to_y(s_cont, 0, LV_ANIM_OFF);
        s_cur_page = 0;
    }

    lv_obj_set_scroll_snap_y(s_cont, LV_SCROLL_SNAP_START);
    lv_obj_add_flag(s_cont, LV_OBJ_FLAG_SCROLLABLE);
    s_wrap_phase = 0;
    dots_refresh();
    lv_area_t after;
    lv_obj_get_coords(moved, &after);
    ESP_LOGI("ui_pages", "wrap -> page %d (moved page screen y %d -> %d, scroll %d -> %d)",
             s_cur_page, before.y1, after.y1,
             scroll_before, lv_obj_get_scroll_y(s_cont));
}

/* 从第一页下拉 → 末页；从末页上推 → 首页。
 * 动画只走一页高度，临时页提前放到目标侧，结束后无跳变地归位。 */
static void wrap_start(bool to_last)
{
    if (s_wrap_phase != 0) return;

    s_wrap_phase = 1;
    s_wrap_to_last = to_last;

    /* 动画期间禁止用户再滚动，避免和 wrap 抢 scroll_y */
    lv_obj_clear_flag(s_cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_snap_y(s_cont, LV_SCROLL_SNAP_NONE);

    if (to_last) {
        /* 末页放到第一页上方：两页在内容坐标里仍然首尾相接 */
        lv_obj_set_y(s_pages[PAGE_LAST], -PAGE_H);
        /* 目标 scroll_y = -PAGE_H；lv_obj_scroll_by 的 dy 与 scroll_y 反向 */
        int dy = lv_obj_get_scroll_y(s_cont) + PAGE_H;
        lv_obj_scroll_by(s_cont, 0, dy, LV_ANIM_ON);
    } else {
        /* 首页放到末页下方：内容坐标 = 末页 y + 一页高度 */
        lv_obj_set_y(s_pages[0], page_y(PAGE_LAST) + PAGE_H);
        /* 目标 scroll_y = 768 + 192；同样注意 dy 与 scroll_y 反向 */
        int dy = lv_obj_get_scroll_y(s_cont) - (page_y(PAGE_LAST) + PAGE_H);
        lv_obj_scroll_by(s_cont, 0, dy, LV_ANIM_ON);
    }

    ESP_LOGI("ui_pages", "wrap start %s (scroll_y=%d)",
             to_last ? "first->last" : "last->first", lv_obj_get_scroll_y(s_cont));
}

/* 滑动结束 → 先判循环，否则按 scroll_y 定位当前页并联动页点。
 * 注意 LVGL 在「松手」和「吸附动画结束」各发一次 SCROLL_END；
 * 只有落到吸附点（误差 ≤4px）才更新页号，避免页点中途闪一下。 */
static void scroll_end_cb(lv_event_t *e)
{
    (void)e;
    if (s_cont == NULL) return;

    if (s_wrap_phase == 2) return;
    if (s_wrap_phase == 1) {
        wrap_finish();
        return;
    }

    int y = lv_obj_get_scroll_y(s_cont);
    if (y <= -WRAP_EDGE) {
        wrap_start(true);
        return;
    }
    if (y >= page_y(PAGE_LAST) + WRAP_EDGE) {
        wrap_start(false);
        return;
    }

    int idx = (y + PAGE_H / 2) / PAGE_H;
    if (idx < 0) idx = 0;
    if (idx > PAGE_LAST) idx = PAGE_LAST;

    int snap_y = page_y(idx);
    int diff = y - snap_y;
    if (diff < 0) diff = -diff;
    if (diff > 4) return;   /* 还在吸附动画途中，等最终落点 */

    if (idx != s_cur_page) {
        s_cur_page = idx;
        dots_refresh();
    }
}

void ui_pages_goto(int idx, bool anim)
{
    if (s_cont == NULL) return;
    if (idx < 0 || idx >= UI_PAGE_COUNT) return;

    /* 跳页（状态栏/压测）可能打断 wrap：先恢复页位和滚动能力 */
    if (s_wrap_phase != 0) {
        pages_restore();
        s_wrap_phase = 0;
        lv_obj_set_scroll_snap_y(s_cont, LV_SCROLL_SNAP_START);
        lv_obj_add_flag(s_cont, LV_OBJ_FLAG_SCROLLABLE);
    }

    s_cur_page = idx;
    lv_obj_scroll_to_y(s_cont, page_y(idx), anim ? LV_ANIM_ON : LV_ANIM_OFF);
    dots_refresh();
}

void ui_pages_test_wrap(int to_last)
{
    if (s_cont == NULL) return;
    ui_pages_goto(to_last ? 0 : PAGE_LAST, false);
    /* 越界 30px：等价于用户继续下滑/上推，SCROLL_END 里会进入 wrap 分支。
     * 注意 lv_obj_scroll_by 的 dy 与 scroll_y 反向：首页下拉要传正数，
     * 末页上推要传负数。 */
    lv_obj_scroll_by(s_cont, 0, to_last ? 30 : -30, LV_ANIM_OFF);
}

void ui_pages_create(lv_obj_t *parent)
{
    /* 内容区：320×192，纵向滚动 + Y 向吸附 */
    s_cont = lv_obj_create(parent);
    lv_obj_set_size(s_cont, 320, PAGE_H);
    lv_obj_set_pos(s_cont, 0, UI_CONTENT_Y);
    lv_obj_set_style_bg_opa(s_cont, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_cont, 0, 0);
    lv_obj_set_style_radius(s_cont, 0, 0);
    lv_obj_set_style_pad_all(s_cont, 0, 0);
    lv_obj_set_scroll_dir(s_cont, LV_DIR_VER);
    lv_obj_set_scroll_snap_y(s_cont, LV_SCROLL_SNAP_START);
    lv_obj_set_scrollbar_mode(s_cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_cont, scroll_end_cb, LV_EVENT_SCROLL_END, NULL);

    /* 五个页面依次纵向排开（每页 320×192，交给各 ui_page_* 模块填内容） */
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        lv_obj_t *page = lv_obj_create(s_cont);
        s_pages[i] = page;
        lv_obj_set_size(page, 320, PAGE_H);
        lv_obj_set_pos(page, 0, page_y(i));
        lv_obj_set_style_bg_opa(page, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(page, 0, 0);
        lv_obj_set_style_radius(page, 0, 0);
        lv_obj_set_style_pad_all(page, 0, 0);
        lv_obj_clear_flag(page, LV_OBJ_FLAG_SCROLLABLE);

        switch (i) {
        case UI_PAGE_HOME:     ui_page_home_create(page);     break;
        case UI_PAGE_CHAT:     ui_page_chat_create(page);     break;
        case UI_PAGE_MUSIC:    ui_page_music_create(page);    break;
        case UI_PAGE_DEVICE:   ui_page_device_create(page);   break;
        case UI_PAGE_SETTINGS: ui_page_settings_create(page); break;
        }
    }

    /* 底部 24px 页点：只留 5 个圆点，去掉原来的 "slide" 英文提示 */
    lv_obj_t *bottom = lv_obj_create(parent);
    lv_obj_set_size(bottom, 320, UI_PAGE_DOTS_H);
    lv_obj_set_pos(bottom, 0, UI_CONTENT_Y + PAGE_H);
    lv_obj_set_style_bg_opa(bottom, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bottom, 0, 0);
    lv_obj_set_style_radius(bottom, 0, 0);
    lv_obj_set_style_pad_all(bottom, 0, 0);
    lv_obj_clear_flag(bottom, LV_OBJ_FLAG_SCROLLABLE);

    const int dot = 6, gap = 10;
    int total = UI_PAGE_COUNT * dot + (UI_PAGE_COUNT - 1) * gap;
    int x0 = (320 - total) / 2;
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        s_dots[i] = lv_obj_create(bottom);
        lv_obj_set_size(s_dots[i], dot, dot);
        lv_obj_set_pos(s_dots[i], x0 + i * (dot + gap), 9);
        lv_obj_set_style_radius(s_dots[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(s_dots[i], 0, 0);
        lv_obj_clear_flag(s_dots[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    }
    dots_refresh();
}
