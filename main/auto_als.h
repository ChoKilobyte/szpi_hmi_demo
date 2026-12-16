#pragma once

/*
 * auto_als —— 摄像头环境光自动亮度服务
 *
 * 架构文档《架构_摄像头环境光.md》§4.2 / §10.2：
 *   - 独立任务持有摄像头与状态机；不碰 LVGL、不直接写 LEDC
 *   - 只在正常亮屏且自动允许时采样；熄屏/屏保/告警/手动暂停/故障退避期间断电
 *   - 有效样本经 als_algorithm 后投 INTENT_AUTO_BRIGHTNESS_TARGET，
 *     由 mainTask 做最终门控与限速写背光（唯一写入口）
 *
 * 所有 notify 接口线程安全、非阻塞；队列满时丢弃并计数，不阻塞调用方。
 */

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AUTO_ALS_SUSPENDED = 0,
    AUTO_ALS_SETTLING,
    AUTO_ALS_WAIT_SAMPLE,
    AUTO_ALS_CAPTURING,
    AUTO_ALS_MANUAL_HOLD,
    AUTO_ALS_BACKOFF,
} auto_als_state_t;

typedef struct {
    auto_als_state_t state;
    bool     screen_off;
    bool     screensaver;
    bool     alert;
    bool     manual_hold;
    bool     disabled;              /* 重复退避后停用，亮屏恢复时重置 */
    int64_t  hold_remaining_ms;
    uint32_t samples_ok;
    uint32_t samples_bad;
    uint32_t targets_posted;
    uint32_t dropped_manual;
    uint32_t dropped_screen;
    uint32_t backoffs;
    uint16_t pid;
    uint16_t width;
    uint16_t height;
    uint32_t mean_y;
    float    l_avg;
    int      mapped;
    int      current;
} auto_als_diag_t;

/* 创建服务任务；不阻塞、不初始化摄像头。失败只返回错误，不影响 UI/音频。 */
esp_err_t auto_als_start(void);

/* 每次屏幕状态变化都通知（屏幕翻转/屏保/告警）。 */
void auto_als_notify_screen(bool screen_off, bool screensaver, bool alert);

/* 人工亮度命令：对齐算法基准并重新计算手动 hold（默认 5min）。 */
void auto_als_notify_manual(int brightness);

/* 自动/手动 PWM 已稳定（斜坡结束）：暂停有效采样 1s，避免屏幕自反馈。 */
void auto_als_notify_settled(void);

/* 自动斜坡进行中：暂停有效采样，直到 busy=false 后再稳定 1s。 */
void auto_als_notify_pwm_busy(bool busy);

/* 路由器最终仲裁后回写实际基准亮度：自动目标被丢弃/恢复亮屏时对齐
 * 算法迟滞基准，避免服务继续拿未生效的目标做比较。 */
void auto_als_notify_output(int brightness);

void auto_als_get_diag(auto_als_diag_t *diag);

#ifdef __cplusplus
}
#endif
