#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "sdkconfig.h"

#include "als_algorithm.h"
#include "als_camera.h"
#include "auto_als.h"
#include "psram_task.h"
#include "ui_intent.h"

static const char *TAG = "auto_als";

#if CONFIG_FREERTOS_UNICORE
#define AUTO_ALS_CORE 0
#else
#define AUTO_ALS_CORE 1
#endif

#define AUTO_ALS_TASK_STACK 6144
#define AUTO_ALS_TASK_PRIO  2
#define AUTO_ALS_QUEUE_LEN  32
#define AUTO_ALS_TICK_MS    50
#define AUTO_ALS_MAX_BACKOFF 5
#define AUTO_ALS_PENDING_TIMEOUT_US (10LL * 1000 * 1000)

typedef enum {
    ALS_CMD_SCREEN = 0,
    ALS_CMD_MANUAL,
    ALS_CMD_SETTLED,
    ALS_CMD_PWM_BUSY,
    ALS_CMD_OUTPUT,
} als_cmd_type_t;

typedef struct {
    als_cmd_type_t type;
    int a;
    int b;
    int c;
} als_cmd_t;

static QueueHandle_t s_queue = NULL;
static TaskHandle_t s_task = NULL;

/* 以下状态只在 auto_als_task 内改写（notify 通过队列串行化）。 */
static auto_als_state_t s_state = AUTO_ALS_SUSPENDED;
static bool s_screen_off;
static bool s_screensaver;
static bool s_alert;
static bool s_manual_hold;
static bool s_pwm_busy;
static bool s_disabled;
static int64_t s_hold_until_us;
static int64_t s_deadline_us;
static int s_consecutive_fail;
static int s_backoff_count;
static uint32_t s_invalid_silent;   /* 内容无效静默跳过的累计次数（仅用于限频日志） */

static als_algo_t s_algo;
static int s_current = 100;
static uint32_t s_samples_ok;
static uint32_t s_samples_bad;
static uint32_t s_targets_posted;
static uint32_t s_dropped_manual;
static uint32_t s_dropped_screen;
static uint32_t s_backoffs;
static bool s_capture_pending;       /* 已向摄像头任务投递采集请求，等待结果队列 */
static uint32_t s_capture_seq;
static uint32_t s_pending_seq;
static int64_t s_capture_submit_us;
static uint16_t s_last_pid;
static uint16_t s_last_w;
static uint16_t s_last_h;
static uint32_t s_last_mean;
static float s_last_lavg;
static int s_last_mapped;

static int clamp_brightness(int v)
{
    if (v < 10) {
        return 10;
    }
    if (v > 100) {
        return 100;
    }
    return v;
}

static bool screen_active(void)
{
    return !s_screen_off && !s_screensaver && !s_alert &&
           !s_manual_hold && !s_disabled;
}

/* 只做非阻塞意图投递：取消在途采集并丢弃其后续结果（按 seq 匹配）。 */
static void cancel_inflight_capture(void)
{
    als_camera_cancel_capture();
    s_capture_pending = false;
}

static void enter_suspended(void)
{
    const bool was_suspended = (s_state == AUTO_ALS_SUSPENDED);
    cancel_inflight_capture();
    (void)als_camera_submit_suspend(true);
    s_state = AUTO_ALS_SUSPENDED;
    /* 只在真正发生状态迁移时打一条，避免滑条拖动/重复屏幕通知刷屏。 */
    if (!was_suspended) {
        ESP_LOGI(TAG, "进入 SUSPENDED: screen_off=%d screensaver=%d alert=%d "
                 "manual_hold=%d disabled=%d pwm_busy=%d",
                 s_screen_off ? 1 : 0, s_screensaver ? 1 : 0, s_alert ? 1 : 0,
                 s_manual_hold ? 1 : 0, s_disabled ? 1 : 0, s_pwm_busy ? 1 : 0);
    }
}

static void enter_settling(int64_t now)
{
    s_state = AUTO_ALS_SETTLING;
    s_deadline_us = now + (int64_t)CONFIG_HMI_AUTO_ALS_SETTLE_MS * 1000;
}

static void enter_wait(int64_t now)
{
    s_state = AUTO_ALS_WAIT_SAMPLE;
    s_deadline_us = now + (int64_t)CONFIG_HMI_AUTO_ALS_SAMPLE_PERIOD_MS * 1000;
}

static void enter_backoff(int64_t now, esp_err_t why)
{
    cancel_inflight_capture();
    (void)als_camera_submit_suspend(true);
    s_backoffs++;
    s_backoff_count++;
    s_state = AUTO_ALS_BACKOFF;
    s_deadline_us = now + (int64_t)CONFIG_HMI_AUTO_ALS_ERROR_BACKOFF_MS * 1000;
    ESP_LOGW(TAG, "摄像头采样失败(%s)，退避 %d ms（连续退避 %d/%d）",
             esp_err_to_name(why), CONFIG_HMI_AUTO_ALS_ERROR_BACKOFF_MS,
             s_backoff_count, AUTO_ALS_MAX_BACKOFF);
}

static void on_capture_failure(esp_err_t why, int64_t now)
{
    s_samples_bad++;
    s_consecutive_fail++;
    if (s_consecutive_fail >= 3) {
        s_consecutive_fail = 0;
        if (s_backoff_count >= AUTO_ALS_MAX_BACKOFF) {
            s_disabled = true;
            enter_suspended();
            ESP_LOGW(TAG, "摄像头连续失败，自动亮度停用（亮屏恢复/用户操作后可重试）");
        } else {
            enter_backoff(now, why);
        }
    } else {
        enter_wait(now);
    }
}

static void on_capture_success(const als_frame_t *frame,
                               const als_camera_diag_t *diag, int64_t now)
{
    s_consecutive_fail = 0;
    s_backoff_count = 0;
    s_samples_ok++;

    als_algo_result_t r;
    if (!als_algo_push(&s_algo, frame, s_current, now, &r)) {
        s_samples_bad++;
        enter_wait(now);
        return;
    }

    s_last_mean = frame->mean_y;
    s_last_lavg = r.l_avg;
    s_last_mapped = r.mapped;

    if (r.changed && r.target != s_current) {
        if (!screen_active()) {
            s_dropped_screen++;
        } else if (intent_post(INTENT_AUTO_BRIGHTNESS_TARGET,
                               clamp_brightness(r.target))) {
            s_current = clamp_brightness(r.target);
            s_targets_posted++;
            ESP_LOGD(TAG, "Y=%u L=%.2f avg=%.2f map=%d -> target=%d",
                     (unsigned)frame->mean_y, r.l, r.l_avg, r.mapped, s_current);
        } else {
            /* 意图队列满：不推进 s_current，下个样本重新判定并重发。 */
            s_dropped_manual++;
        }
    }

    if ((s_samples_ok % 20) == 1) {
        const als_camera_diag_t *d = diag;
        ESP_LOGI(TAG, "diag: ok=%u bad=%u empty=%u timeout=%u err=%u alloc_fail=%u "
                 "reinit=%u pid=0x%02x %ux%u(src %ux%u) Y=%u L=%.2f map=%d cur=%d backoff=%u",
                 (unsigned)s_samples_ok, (unsigned)s_samples_bad,
                 (unsigned)d->frames_empty, (unsigned)d->timeouts, (unsigned)d->errors,
                 (unsigned)d->alloc_fail, (unsigned)d->reinits,
                 (unsigned)d->pid, (unsigned)frame->width, (unsigned)frame->height,
                 (unsigned)d->src_width, (unsigned)d->src_height,
                 (unsigned)frame->mean_y, r.l_avg, r.mapped, s_current,
                 (unsigned)s_backoffs);
        ESP_LOGI(TAG, "mem: internal=%u (largest %u) PSRAM=%u (largest %u) stack_hwm=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
                 (unsigned)uxTaskGetStackHighWaterMark(NULL));
    }

    enter_wait(now);
}

static void handle_cmd(const als_cmd_t *cmd, int64_t now)
{
    switch (cmd->type) {
    case ALS_CMD_SCREEN: {
        bool was_screen_off = s_screen_off;
        s_screen_off = cmd->a != 0;
        s_screensaver = cmd->b != 0;
        s_alert = cmd->c != 0;

        bool restore = was_screen_off && !s_screen_off && !s_screensaver && !s_alert;
        if (restore && s_disabled) {
            s_disabled = false;
            s_backoff_count = 0;
            s_consecutive_fail = 0;
            ESP_LOGI(TAG, "亮屏恢复，重新允许摄像头自动亮度");
        }

        if (!screen_active()) {
            s_dropped_screen++;
            enter_suspended();          /* 内部 cancel + 投递挂起命令 */
        } else if (s_state == AUTO_ALS_SUSPENDED) {
            enter_settling(now);
        }
        break;
    }

    case ALS_CMD_MANUAL:
        s_pwm_busy = false;
        s_manual_hold = true;
        s_hold_until_us = now +
            (int64_t)CONFIG_HMI_AUTO_ALS_MANUAL_HOLD_MIN * 60LL * 1000 * 1000;
        s_current = clamp_brightness(cmd->a);
        if (s_disabled) {
            /* 用户操作后允许有界重试（文档 §11.3）。 */
            s_disabled = false;
            s_backoff_count = 0;
            s_consecutive_fail = 0;
        }
        enter_suspended();      /* 手动 hold 期间摄像头可完全断电 */
        break;

    case ALS_CMD_SETTLED:
        if (screen_active() &&
                (s_state == AUTO_ALS_WAIT_SAMPLE || s_state == AUTO_ALS_CAPTURING)) {
            if (s_state == AUTO_ALS_CAPTURING) {
                cancel_inflight_capture();
            }
            enter_settling(now);
        }
        break;

    case ALS_CMD_OUTPUT:
        s_current = clamp_brightness(cmd->a);
        break;

    case ALS_CMD_PWM_BUSY:
        s_pwm_busy = cmd->a != 0;
        if (s_pwm_busy) {
            cancel_inflight_capture();
            if (screen_active() &&
                    (s_state == AUTO_ALS_WAIT_SAMPLE || s_state == AUTO_ALS_CAPTURING)) {
                enter_settling(now);
            }
        } else if (screen_active() &&
                   (s_state == AUTO_ALS_SETTLING || s_state == AUTO_ALS_WAIT_SAMPLE ||
                    s_state == AUTO_ALS_CAPTURING)) {
            if (s_state == AUTO_ALS_CAPTURING) {
                cancel_inflight_capture();
            }
            enter_settling(now);
        }
        break;

    default:
        break;
    }
}

static void run_state(int64_t now)
{
    /* 手动 hold 到期由这里统一处理：屏幕状态变化可能把 state 提前改成
     * SUSPENDED，因此不能只在 MANUAL_HOLD 分支里检查。 */
    if (s_manual_hold && now >= s_hold_until_us) {
        s_manual_hold = false;
        if (screen_active() && s_state == AUTO_ALS_SUSPENDED) {
            enter_settling(now);
        }
    }

    switch (s_state) {
    case AUTO_ALS_SUSPENDED:
        if (screen_active()) {
            enter_settling(now);
        }
        break;

    case AUTO_ALS_SETTLING:
        if (!screen_active()) {
            enter_suspended();
        } else if (!s_pwm_busy && now >= s_deadline_us) {
            enter_wait(now);
        }
        break;

    case AUTO_ALS_WAIT_SAMPLE:
        if (!screen_active()) {
            enter_suspended();
        } else if (now >= s_deadline_us) {
            s_state = AUTO_ALS_CAPTURING;
        }
        break;

    case AUTO_ALS_CAPTURING: {
        if (!screen_active()) {
            enter_suspended();
            break;
        }

        if (s_capture_pending) {
            if (now - s_capture_submit_us > AUTO_ALS_PENDING_TIMEOUT_US) {
                /* 摄像头任务长时间无回传：按超时故障退避，不能让状态机卡死。 */
                cancel_inflight_capture();
                on_capture_failure(ESP_ERR_TIMEOUT, now);
            }
            break;
        }

        /* UI/状态机只做非阻塞投递；init/ioctl/取帧/降采样全在 als_cam 任务。 */
        uint32_t seq = ++s_capture_seq;
        if (als_camera_submit_capture(seq) == ESP_OK) {
            s_capture_pending = true;
            s_pending_seq = seq;
            s_capture_submit_us = now;
        }
        break;
    }

    case AUTO_ALS_MANUAL_HOLD:
        if (now >= s_hold_until_us) {
            s_manual_hold = false;
            if (screen_active()) {
                enter_settling(now);
            } else {
                enter_suspended();
            }
        }
        break;

    case AUTO_ALS_BACKOFF:
        if (!screen_active()) {
            enter_suspended();
        } else if (now >= s_deadline_us) {
            enter_settling(now);
        }
        break;

    default:
        enter_suspended();
        break;
    }
}

/* 非阻塞消费摄像头任务回传的结果；过期/已取消请求（seq 不匹配）直接丢弃。 */
static void poll_capture_results(int64_t now)
{
    als_camera_result_t res;
    while (als_camera_try_get_result(&res)) {
        if (!s_capture_pending || res.seq != s_pending_seq) {
            continue;
        }
        if (s_state != AUTO_ALS_CAPTURING) {
            s_capture_pending = false;
            continue;
        }
        s_capture_pending = false;

        if (res.cancelled) {
            /* 被熄屏/手动暂停/PWM 斜坡打断：不算故障；是否断电由
             * 下一条屏幕状态命令决定。 */
            enter_settling(now);
            continue;
        }
        if (res.err != ESP_OK) {
            /* 内容无效（全黑/饱和/镜头遮挡）是软失败：不进窗口、不升级为
             * 驱动退避；只有驱动/超时/内存错误才累计连续失败。 */
            if (res.err == ESP_ERR_INVALID_RESPONSE && res.ready) {
                s_samples_bad++;
                /* 每 10 次静默失败最多打 1 条（首次立即打），避免坏画面刷屏。 */
                if ((++s_invalid_silent % 10U) == 1U) {
                    const uint32_t total = res.frame.total_pixels;
                    ESP_LOGI(TAG, "内容无效静默跳过 #%u: mean_y=%u dark=%u/%u(%.1f%%) "
                             "sat=%u/%u(%.1f%%) invalid=%s",
                             (unsigned)s_invalid_silent, (unsigned)res.frame.mean_y,
                             (unsigned)res.frame.dark_pixels, (unsigned)total,
                             total ? (100.0f * (float)res.frame.dark_pixels / (float)total) : 0.0f,
                             (unsigned)res.frame.sat_pixels, (unsigned)total,
                             total ? (100.0f * (float)res.frame.sat_pixels / (float)total) : 0.0f,
                             als_algo_invalid_reason(&res.frame));
                }
                enter_wait(now);
                continue;
            }
            on_capture_failure(res.err, now);
            continue;
        }

        s_last_pid = res.diag.pid;
        s_last_w = res.frame.width;
        s_last_h = res.frame.height;
        on_capture_success(&res.frame, &res.diag, now);
    }
}

static void auto_als_task(void *arg)
{
    (void)arg;
    als_algo_reset(&s_algo);

    for (;;) {
        als_cmd_t cmd;
        if (xQueueReceive(s_queue, &cmd, pdMS_TO_TICKS(AUTO_ALS_TICK_MS)) == pdTRUE) {
            handle_cmd(&cmd, esp_timer_get_time());
        }
        int64_t now = esp_timer_get_time();
        poll_capture_results(now);
        run_state(now);
    }
}

esp_err_t auto_als_start(void)
{
#if !CONFIG_HMI_AUTO_ALS_ENABLED
    ESP_LOGI(TAG, "自动亮度已关闭（Kconfig）");
    return ESP_OK;
#else
    if (s_task) {
        return ESP_OK;
    }

    if (als_camera_service_start() != ESP_OK) {
        ESP_LOGE(TAG, "摄像头 IO 任务启动失败（自动亮度降级）");
        return ESP_ERR_NO_MEM;
    }

    s_queue = xQueueCreate(AUTO_ALS_QUEUE_LEN, sizeof(als_cmd_t));
    if (!s_queue) {
        return ESP_ERR_NO_MEM;
    }

    BaseType_t ok = hmi_task_create_psram(auto_als_task, "auto_als",
                                          AUTO_ALS_TASK_STACK, NULL,
                                          AUTO_ALS_TASK_PRIO, &s_task,
                                          AUTO_ALS_CORE);
    if (ok != pdPASS) {
        vQueueDelete(s_queue);
        s_queue = NULL;
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "auto_als 服务启动（周期 %d ms，手动 hold %d min）",
             CONFIG_HMI_AUTO_ALS_SAMPLE_PERIOD_MS,
             CONFIG_HMI_AUTO_ALS_MANUAL_HOLD_MIN);
    return ESP_OK;
#endif
}

void auto_als_notify_screen(bool screen_off, bool screensaver, bool alert)
{
    if (screen_off || screensaver || alert) {
        als_camera_cancel_capture();
    }
    if (!s_queue) {
        return;
    }
    als_cmd_t cmd = {
        .type = ALS_CMD_SCREEN,
        .a = screen_off ? 1 : 0,
        .b = screensaver ? 1 : 0,
        .c = alert ? 1 : 0,
    };
    if (xQueueSend(s_queue, &cmd, 0) != pdTRUE) {
        s_dropped_screen++;
    }
}

void auto_als_notify_manual(int brightness)
{
    als_camera_cancel_capture();
    if (!s_queue) {
        return;
    }
    als_cmd_t cmd = { .type = ALS_CMD_MANUAL, .a = brightness };
    if (xQueueSend(s_queue, &cmd, 0) != pdTRUE) {
        s_dropped_manual++;
    }
}

void auto_als_notify_pwm_busy(bool busy)
{
    if (busy) {
        als_camera_cancel_capture();
    }
    if (!s_queue) {
        return;
    }
    als_cmd_t cmd = { .type = ALS_CMD_PWM_BUSY, .a = busy ? 1 : 0 };
    xQueueSend(s_queue, &cmd, 0);
}

void auto_als_notify_output(int brightness)
{
    if (!s_queue) {
        return;
    }
    als_cmd_t cmd = { .type = ALS_CMD_OUTPUT, .a = brightness };
    xQueueSend(s_queue, &cmd, 0);
}

void auto_als_get_diag(auto_als_diag_t *diag)
{
    if (!diag) {
        return;
    }
    memset(diag, 0, sizeof(*diag));
    diag->state = s_state;
    diag->screen_off = s_screen_off;
    diag->screensaver = s_screensaver;
    diag->alert = s_alert;
    diag->manual_hold = s_manual_hold;
    (void)s_pwm_busy;
    diag->disabled = s_disabled;
    diag->hold_remaining_ms = (s_manual_hold && s_hold_until_us > esp_timer_get_time())
                              ? (s_hold_until_us - esp_timer_get_time()) / 1000 : 0;
    diag->samples_ok = s_samples_ok;
    diag->samples_bad = s_samples_bad;
    diag->targets_posted = s_targets_posted;
    diag->dropped_manual = s_dropped_manual;
    diag->dropped_screen = s_dropped_screen;
    diag->backoffs = s_backoffs;
    diag->pid = s_last_pid;
    diag->width = s_last_w;
    diag->height = s_last_h;
    diag->mean_y = s_last_mean;
    diag->l_avg = s_last_lavg;
    diag->mapped = s_last_mapped;
    diag->current = s_current;
}
