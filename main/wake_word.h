#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 启动常驻 WakeNet 唤醒任务（core 0，低优先级；模型内嵌在应用 rodata）。 */
bool wake_word_start(void);

#ifdef __cplusplus
}
#endif
