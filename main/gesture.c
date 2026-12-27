#include "gesture.h"

#include <math.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp32_s3_szp.h"
#include "psram_task.h"
#include "ui_intent.h"
#include "orientation.h"

/*
 * 检测依据（acc 原始值，±4g 量程下 1g ≈ 4096 LSB）：
 *  - 屏幕朝下：acc_z < -2500 持续 500ms；翻回：acc_z > 2500 持续 500ms
 *  - 摇晃：|a| 短时多次（≥3 次 / 600ms）偏离 1g 超阈值，1s 锁存
 *  - 拿起：静置（|Δa| 很小）≥1.5s 后倾角/加速度突变
 */

/* 量程与换算：QMI8658A 配置为 ±4g（CTRL2=0x95），灵敏度 8192 LSB/g。
 * 注意：早期版本按 4096 写（当成了 ±8g），静止时 ||a|-1g| 恒≈4000，
 * 于是 600ms 内连报 3 次 SHAKE —— 这就是"静置摇晃误报"的真正根因。 */
#define G_ONE            8192     // 1g 对应的原始值（±4g 量程）
#define FLIP_DOWN_TH     (-2500)
#define FLIP_UP_TH       2500
#define FLIP_HOLD_MS     500
#define SHAKE_DELTA_TH   3400     // ||a|-1g| 超此值算一次甩动
#define SHAKE_CNT_TH     3        // 600ms 内 3 次
#define SHAKE_WIN_MS     600
#define SHAKE_LOCK_MS    1000     // 1s 锁存防抖
#define STILL_DELTA_TH   600      // 静置判定：相邻两次采样差
#define STILL_NEED_MS    1500
#define PICKUP_DELTA_TH  2600     // 突变阈值

static const char *TAG = "gesture";

static void gesture_task(void *arg)
{
    t_sQMI8658 imu = {0};
    bool face_down = false;
    int down_ms = 0, up_ms = 0;

    int last_mag = G_ONE;
    int shake_cnt = 0, shake_win_ms = 0, shake_lock_ms = 0;

    int still_ms = 0;
    int last_ax = 0, last_ay = 0, last_az = 0;
    bool first = true;

    for (;;) {
        qmi8658_fetch_angleFromAcc(&imu);

        int ax = imu.acc_x, ay = imu.acc_y, az = imu.acc_z;
        /* 姿态自动旋转：与下面三个手势共用同一份 10Hz 采样，互不抢占 */
        orientation_feed(ax, ay, az);
        int mag = (int)sqrtf((float)ax * ax + (float)ay * ay + (float)az * az);
        int dmag = abs(mag - G_ONE);
        int dacc = abs(ax - last_ax) + abs(ay - last_ay) + abs(az - last_az);

        /* ---- 翻转（屏幕朝下静音 / 翻回恢复） ---- */
        if (!face_down) {
            if (az < FLIP_DOWN_TH) {
                down_ms += 100;
                if (down_ms >= FLIP_HOLD_MS) {
                    face_down = true;
                    down_ms = 0;
                    intent_post(INTENT_FLIP_DOWN, 0);
                    ESP_LOGI(TAG, "FLIP_DOWN");
                }
            } else {
                down_ms = 0;
            }
        } else {
            if (az > FLIP_UP_TH) {
                up_ms += 100;
                if (up_ms >= FLIP_HOLD_MS) {
                    face_down = false;
                    up_ms = 0;
                    intent_post(INTENT_FLIP_UP, 0);
                    ESP_LOGI(TAG, "FLIP_UP");
                }
            } else {
                up_ms = 0;
            }
        }

        /* ---- 摇晃（600ms 窗口内 ≥3 次大幅甩动，1s 锁存） ---- */
        if (shake_lock_ms > 0) {
            shake_lock_ms -= 100;
        } else {
            if (dmag > SHAKE_DELTA_TH && dmag > abs(last_mag - G_ONE) ) {
                /* 只在加速度上冲沿计一次 */
                shake_cnt++;
                shake_win_ms = SHAKE_WIN_MS;
                if (shake_cnt >= SHAKE_CNT_TH) {
                    shake_cnt = 0;
                    shake_win_ms = 0;
                    shake_lock_ms = SHAKE_LOCK_MS;
                    intent_post(INTENT_SHAKE, 0);
                    ESP_LOGI(TAG, "SHAKE");
                }
            }
            if (shake_win_ms > 0) {
                shake_win_ms -= 100;
                if (shake_win_ms <= 0) shake_cnt = 0;   // 窗口过期清零
            }
        }

        /* ---- 拿起（静置 ≥1.5s 后加速度突变） ---- */
        if (!first) {
            if (dacc < STILL_DELTA_TH) {
                still_ms += 100;
            } else {
                if (still_ms >= STILL_NEED_MS && dacc > PICKUP_DELTA_TH) {
                    intent_post(INTENT_PICKUP, 0);
                    ESP_LOGI(TAG, "PICKUP");
                }
                still_ms = 0;
            }
        }

        first = false;
        last_ax = ax; last_ay = ay; last_az = az;
        last_mag = mag;

        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void gesture_start(void)
{
    /* UI 核：手势只投意图，和 LVGL 同核（Core 0）；I2C 读很轻，100ms 一次 */
#if CONFIG_FREERTOS_UNICORE
    BaseType_t ok = hmi_task_create_psram_anycore(gesture_task, "gesture_task",
                                                  4096, NULL, 3, NULL);
#else
    BaseType_t ok = hmi_task_create_psram(gesture_task, "gesture_task", 2560,
                                          NULL, 3, NULL, 0);
#endif
    if (ok != pdPASS) {
        ESP_LOGW("tasks", "gesture_task 创建失败（手势/旋转降级，不重启）");
    } else {
        ESP_LOGI("tasks", "gesture_task: core=0 prio=3 stack=psram");
    }
}
