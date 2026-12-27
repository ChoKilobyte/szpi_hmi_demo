#pragma once

#include <stdbool.h>

/*
 * ota_ui —— 系统更新面板（LVGL 顶层弹窗）
 *
 * 从首页「状态卡 → 状态详情 → 右上角 检查更新」打开。所有 LVGL 调用都在
 * LVGL 任务上下文内（打开来自触摸回调，状态刷新由 lv_timer 周期驱动），
 * 不在 OTA 工作线程里直接操作 LVGL 控件。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 打开（或重新置顶）OTA 面板；须在持有 LVGL 锁/任务上下文时调用。 */
void ota_ui_open(void);

/* 面板当前是否可见（OTA 期间可用于冻结底层动画）。 */
bool ota_ui_is_open(void);

#ifdef __cplusplus
}
#endif
