#pragma once

/*
 * orientation —— 用 QMI8658A 加速度做屏幕方向检测（0°/180° 生效）
 *
 * 采样在 gesture 任务的 10Hz 循环里完成（同一颗 IMU，不重复开任务），
 * 这里只做「角度 → 四档 → 迟滞/防抖 → 投意图」。
 *
 * 平放豁免：|az| 占主导（设备平放/扣在桌上）时不切换方向，保持上次——
 * 与 gesture.c 的 FLIP（扣下静音）天然分工：平放归静音，立起来转才归转屏。
 */

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

void orientation_init(void);      /* 读 NVS 恢复「自动旋转」开关（需 NVS 可用） */

/* 10Hz 喂原始加速度（1g≈4096 LSB，±4g 量程） */
void orientation_feed(int ax, int ay, int az);

bool orientation_get_auto(void);
void orientation_set_auto(bool on);   /* 写 NVS，掉电保持 */

/* 运行时校准：把「当前滤波后姿态」记为 0° 基准并写 NVS。
 * 之后所有方向档位都相对该基准计算。IMU 还没出数时返回 ESP_ERR_INVALID_STATE。 */
esp_err_t orientation_calibrate(void);
bool  orientation_is_calibrated(void);   /* NVS 里是否已有校准基准 */
float orientation_get_ref(void);         /* 当前等效零点（校准值或编译期偏移） */

int orientation_get_angle(void);      /* 当前显示方向：0 / 180 */
int orientation_get_detected(void);   /* 最近一次四档分类：0/90/180/270，-1 未定 */

/* 调试：强制在 0°/180° 之间切一次（Kconfig HMI_ORIENT_DEBUG_CYCLE） */
void orientation_force_next(void);

#if CONFIG_HMI_ORIENT_SELFTEST
/* 开机自检：10s 后 0→180，3s 后 180→0（Kconfig HMI_ORIENT_SELFTEST） */
void orientation_selftest_start(void);
#endif

#ifdef __cplusplus
}
#endif
