#pragma once

/* gesture —— QMI8658A 手势检测（§7）：翻转静音 / 摇晃切歌 / 拿起亮屏 */

#ifdef __cplusplus
extern "C" {
#endif

void gesture_start(void);   // 创建 100ms 轮询任务

#ifdef __cplusplus
}
#endif
