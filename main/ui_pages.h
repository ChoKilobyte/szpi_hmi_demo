#pragma once

/* ui_pages —— 五页容器（纵向滑动切页 + 首尾循环）+ 底部 24px 页点指示器（§3.1/§4） */

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    UI_PAGE_HOME = 0,
    UI_PAGE_CHAT,
    UI_PAGE_MUSIC,
    UI_PAGE_DEVICE,
    UI_PAGE_SETTINGS,
    UI_PAGE_COUNT
};

void ui_pages_create(lv_obj_t *parent);

/* 切到指定页（anim=true 平滑滚动） */
void ui_pages_goto(int idx, bool anim);

/* 当前页号（LVGL 滚动事件里更新；主任务只读） */
int ui_pages_current(void);

/* 回归测试（HMI_UI_STRESS 用）：模拟一次越界拖拽，触发首尾循环。
 * to_last=true：首页继续下拉 → 末页；false：末页继续上推 → 首页。 */
void ui_pages_test_wrap(int to_last);

#ifdef __cplusplus
}
#endif
