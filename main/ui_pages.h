#pragma once

/* ui_pages —— v3 纵向三页（不循环）+ 右侧可点击页点；屏保是独立全局层。 */

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    UI_PAGE_HOME = 0,
    UI_PAGE_MUSIC,
    UI_PAGE_DEVICE,
    UI_PAGE_COUNT
};

void ui_pages_create(lv_obj_t *parent);
void ui_pages_goto(int idx, bool anim);
int ui_pages_current(void);
/* 旧压力测试入口保留：现在验证原生边界回弹，不再循环。 */
void ui_pages_test_wrap(int to_last);
/* Apple 首页可见性：false 时旧页保留对象但不绘制/不接触摸。 */
void ui_pages_set_visible(bool visible);

#ifdef __cplusplus
}
#endif
