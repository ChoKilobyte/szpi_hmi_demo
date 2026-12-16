#include "ui_pages.h"

#include "ui_page_device.h"
#include "ui_page_home.h"
#include "ui_page_music.h"
#include "ui_screensaver.h"
#include "ui_theme.h"

#define PAGE_H           240
#define PAGE_LAST        (UI_PAGE_COUNT - 1)
#define PAGE_ANIM_MS     220
#define GUIDE_ANIM_MS    300
#define GUIDE_REVEAL_PX  24

static lv_obj_t *s_cont;
static lv_obj_t *s_dots[UI_PAGE_COUNT];
static lv_obj_t *s_dot_hits[UI_PAGE_COUNT];
static int s_cur_page;
static int s_guide_phase;       /* 0=结束，1=露出下一页，2=回位 */

static int page_y(int idx)
{
    return idx * PAGE_H;
}

static int page_from_scroll(void)
{
    int idx = (lv_obj_get_scroll_y(s_cont) + PAGE_H / 2) / PAGE_H;
    if (idx < 0) idx = 0;
    if (idx > PAGE_LAST) idx = PAGE_LAST;
    return idx;
}

static void dots_refresh(void)
{
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        lv_obj_set_height(s_dots[i], i == s_cur_page ? 20 : 7);
        lv_obj_set_style_bg_color(s_dots[i], i == s_cur_page ? UI_COLOR_TEXT : UI_COLOR_TRACK, 0);
        lv_obj_center(s_dots[i]);
    }
    ui_page_music_sync_visibility();
}

/* LVGL 创建的原生滚动动画统一为 220ms ease_out，页点直达也走同一入口。 */
static void scroll_begin_cb(lv_event_t *e)
{
    ui_screensaver_activity();
    ui_page_music_sync_visibility();
    lv_anim_t *a = lv_event_get_param(e);
    if (a) {
        lv_anim_set_time(a, s_guide_phase ? GUIDE_ANIM_MS : PAGE_ANIM_MS);
        lv_anim_set_path_cb(a, lv_anim_path_ease_out);
    }
}

static void scroll_sync_cb(lv_event_t *e)
{
    (void)e;
    ui_page_music_sync_visibility();
}

static void scroll_end_cb(lv_event_t *e)
{
    (void)e;
    if (s_cont == NULL) return;

    if (s_guide_phase == 1) {
        s_guide_phase = 2;
        lv_obj_scroll_to_y(s_cont, 0, LV_ANIM_ON);
        return;
    }
    if (s_guide_phase == 2) {
        s_guide_phase = 0;
        return;
    }

    int y = lv_obj_get_scroll_y(s_cont);
    /* 压测产生的越界也由原生滚动动画回位；正常触摸由 LVGL 弹性滚动处理。 */
    if (y < 0 || y > page_y(PAGE_LAST)) {
        lv_obj_scroll_to_y(s_cont, page_y(s_cur_page), LV_ANIM_ON);
        return;
    }

    int idx = page_from_scroll();
    int diff = y - page_y(idx);
    if (diff < 0) diff = -diff;
    if (diff > 4) return;       /* 松手事件先到，等吸附动画的最终落点 */
    s_cur_page = idx;
    dots_refresh();
}

static void dot_click_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    ui_screensaver_activity();
    ui_pages_goto(idx, true);
}

void ui_pages_goto(int idx, bool anim)
{
    if (s_cont == NULL || idx < 0 || idx >= UI_PAGE_COUNT) return;
    s_guide_phase = 0;
    s_cur_page = idx;
    dots_refresh();
    lv_obj_scroll_to_y(s_cont, page_y(idx), anim ? LV_ANIM_ON : LV_ANIM_OFF);
}

int ui_pages_current(void)
{
    if (s_cont) s_cur_page = page_from_scroll();
    return s_cur_page;
}

void ui_pages_test_wrap(int to_last)
{
    if (s_cont == NULL) return;
    ui_pages_goto(to_last ? UI_PAGE_HOME : PAGE_LAST, false);
    /* 保留旧压测入口，但只验证三页边界回弹，不再循环。 */
    lv_obj_scroll_by(s_cont, 0, to_last ? GUIDE_REVEAL_PX : -GUIDE_REVEAL_PX, LV_ANIM_ON);
}

static void first_guide(void)
{
    s_guide_phase = 1;
    lv_obj_scroll_to_y(s_cont, GUIDE_REVEAL_PX, LV_ANIM_ON);
}

void ui_pages_create(lv_obj_t *parent)
{
    /* 三页全屏显示；触摸、惯性、吸附和弹性全部由 LVGL 处理。 */
    s_cont = lv_obj_create(parent);
    lv_obj_set_size(s_cont, 320, PAGE_H);
    lv_obj_set_pos(s_cont, 0, 0);
    lv_obj_set_style_bg_color(s_cont, UI_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(s_cont, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_cont, 0, 0);
    lv_obj_set_style_radius(s_cont, 0, 0);
    lv_obj_set_style_pad_all(s_cont, 0, 0);
    lv_obj_set_scroll_dir(s_cont, LV_DIR_VER);
    lv_obj_set_scroll_snap_y(s_cont, LV_SCROLL_SNAP_CENTER);
    lv_obj_set_scrollbar_mode(s_cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(s_cont, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_ONE |
                    LV_OBJ_FLAG_SCROLL_MOMENTUM | LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_add_event_cb(s_cont, scroll_begin_cb, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(s_cont, scroll_sync_cb, LV_EVENT_SCROLL, NULL);
    lv_obj_add_event_cb(s_cont, scroll_end_cb, LV_EVENT_SCROLL_END, NULL);

    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        lv_obj_t *page = lv_obj_create(s_cont);
        lv_obj_set_size(page, 320, PAGE_H);
        lv_obj_set_pos(page, 0, page_y(i));
        lv_obj_set_style_bg_color(page, UI_COLOR_BG, 0);
        lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(page, 0, 0);
        lv_obj_set_style_radius(page, 0, 0);
        lv_obj_set_style_pad_all(page, 0, 0);
        lv_obj_clear_flag(page, LV_OBJ_FLAG_SCROLLABLE);
        if (i == UI_PAGE_HOME) ui_page_home_create(page);
        if (i == UI_PAGE_MUSIC) ui_page_music_create(page);
        if (i == UI_PAGE_DEVICE) ui_page_device_create(page);
    }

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
        s_dot_hits[i] = hit;
        s_dots[i] = lv_obj_create(hit);
        lv_obj_set_size(s_dots[i], 6, i == 0 ? 20 : 7);
        lv_obj_set_style_radius(s_dots[i], 3, 0);
        lv_obj_set_style_border_width(s_dots[i], 0, 0);
        lv_obj_set_style_pad_all(s_dots[i], 0, 0);
        lv_obj_clear_flag(s_dots[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_center(s_dots[i]);
    }
    s_cur_page = UI_PAGE_HOME;
    dots_refresh();
    first_guide();
}


/* Apple 首页覆盖时，旧三页与页点只保留对象（intent 回调仍可安全访问），
 * 不再参与绘制与触摸；恢复时一并显示。 */
void ui_pages_set_visible(bool visible)
{
    if (s_cont) {
        if (visible) lv_obj_clear_flag(s_cont, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_cont, LV_OBJ_FLAG_HIDDEN);
    }
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        if (s_dot_hits[i] == NULL) continue;
        if (visible) lv_obj_clear_flag(s_dot_hits[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_dot_hits[i], LV_OBJ_FLAG_HIDDEN);
    }
}
