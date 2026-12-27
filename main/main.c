#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_lvgl_port.h"

#include "esp32_s3_szp.h"
#include "ui_intent.h"
#include "ui_fonts.h"
#include "ui_theme.h"
#include "audio_visual.h"
#include "led.h"
#include "ui_hd_home.h"
#include "ui_alert.h"
#include "ui_toast.h"
#include "tone_gen.h"
#include "gesture.h"
#include "wifi_net.h"
#include "audio_out.h"
#include "airplay_esp32.h"
#include "orientation.h"
#include "s3_hd_render.h"
#include "auto_als.h"
#include "home_model.h"
#include "butler_service.h"
#include "mijia_service.h"
#include "voice_ai.h"
#include "wake_word.h"
#include "asset_store.h"
#include "ota_manager.h"
#include "ui_bitmap_font.h"
#include "psram_task.h"

/* P0 渲染内核自检（仅编译期，不产生运行代码）：
 * 320x240 RGB565 帧缓冲 = 153600 字节，放 PSRAM。 */
_Static_assert(sizeof(uint16_t) * S3_HD_WIDTH * S3_HD_HEIGHT == 153600,
               "S3 HD framebuffer must be 153600 bytes");
_Static_assert(S3_HD_FB_BYTES == 153600, "S3_HD_FB_BYTES must be 153600");

static const char *TAG = "hmi_demo";

/* GPIO ISR service 是进程级单例：boot_key_init() 在启动时安装一次，并把这个
 * 状态告知 DVP 驱动（patches/espressif__esp_cam_sensor_2.7.0_dvp_isr_once.patch），
 * 避免控制器每次创建都重复 gpio_install_isr_service() 刷屏。 */
static bool s_gpio_isr_service_ready;
bool hmi_gpio_isr_service_ready(void);
bool hmi_gpio_isr_service_ready(void)
{
    return s_gpio_isr_service_ready;
}

/* 整页切换压力测试（回归用，默认关闭；置 1 后开机 6s 起每 400ms 切一页，共 60 次） */
#define HMI_UI_STRESS 0

/* 核间分工（与 components/airplay_esp32/src/airplay_tasks.h 保持一致）：
 * Core 0 = UI（LVGL/手势/按键），Core 1 = 音频（AirPlay + 麦克风 + 提示音） */
#if CONFIG_FREERTOS_UNICORE
#define HMI_UI_CORE    0
#define HMI_AUDIO_CORE 0
#else
#define HMI_UI_CORE    0
#define HMI_AUDIO_CORE 1
#endif

/*---------------- 全局状态（状态单一数据源，§5 两条纪律之一） ----------------*/
static ui_state_t s_state = UI_STATE_IDLE;
static int s_volume = 70;
static int s_brightness = 100;
static bool s_music_playing = false;
static bool s_online = false;
static bool s_screen_off = false;
static bool s_flip_muted = false;

/*---------------- 摄像头环境光自动亮度（架构文档 §6.3 / §7） ----------------*/
/* s_brightness 仍是「正常亮屏基准亮度」单一数据源；s_brightness_mp 是限速斜坡
 * 的定点中间量（千分之一百分点）。自动目标绝不直接写 LEDC。 */
static int s_auto_target = 100;
static int s_brightness_mp = 100000;
static bool s_auto_brightness_enabled = true;   /* 快捷控制页“自动亮度”开关 */
static int64_t s_manual_hold_until_us = 0;
static esp_timer_handle_t s_ramp_timer;
static bool s_ramp_running = false;
static int64_t s_ramp_last_us = 0;

static void als_notify_screen_state(void)
{
    auto_als_notify_screen(s_screen_off, false, s_state == UI_STATE_ALERT);
}

/*---------------- 流程定时器（仅自动亮度斜坡；语音超时由 voice_ai 会话任务负责） ----------------*/

/* 只投事件：真正的 LEDC 写入仍在 mainTask（文档 §10.3）。 */
static void timer_cb_ramp(void *arg)
{
    (void)arg;
    intent_post(INTENT_T_BACKLIGHT_RAMP, 0);
}

static void timers_init(void)
{
    const esp_timer_create_args_t a4 = { .callback = timer_cb_ramp,   .name = "blramp" };
    if (esp_timer_create(&a4, &s_ramp_timer) != ESP_OK) {
        s_ramp_timer = NULL;      /* 退化为一次写入，不因自动亮度拖垮整机 */
        ESP_LOGW(TAG, "背光斜坡定时器创建失败，自动亮度改用直接限幅写入");
    }
}

/*---------------- BOOT 键（GPIO0 上拉，下降沿中断） ----------------*/
/* 短按=PTT（等待双击窗口），双击=手动翻转屏幕，长按3s=告警演示。 */
#define BOOT_GPIO             GPIO_NUM_0
#define LONG_PRESS_MS         3000
#define DOUBLE_CLICK_WINDOW_US 400000

static QueueHandle_t s_boot_q = NULL;

static void IRAM_ATTR boot_isr(void *arg)
{
    (void)arg;
    if (s_boot_q == NULL) return;
    uint32_t n = 1;
    BaseType_t hp = pdFALSE;
    xQueueSendFromISR(s_boot_q, &n, &hp);
    if (hp == pdTRUE) portYIELD_FROM_ISR();
}

static void boot_post_intent(intent_type_t type, const char *what)
{
    bool ok = intent_post(type, 0);
    if (!ok) {
        ESP_LOGE(TAG, "BOOT %s: intent_post(type=%d) 失败（意图队列满？）",
                 what, (int)type);
    } else {
        ESP_LOGI(TAG, "BOOT %s -> intent=%d", what, (int)type);
    }
}

static void boot_task(void *arg)
{
    (void)arg;
    bool raw_down = (gpio_get_level(BOOT_GPIO) == 0);
    bool candidate_down = raw_down;
    bool stable_down = raw_down;
    bool pending_click = false;
    bool this_is_double = false;
    bool long_fired = false;
    int64_t candidate_since_us = esp_timer_get_time();
    int64_t press_start_us = candidate_since_us;
    int64_t first_click_us = 0;

    ESP_LOGI(TAG, "boot_task 启动：GPIO%d 轮询消抖+ISR唤醒 level=%d（短按PTT/双击旋转/长按3s告警）",
             (int)BOOT_GPIO, stable_down ? 0 : 1);

    for (;;) {
        uint32_t n;
        if (s_boot_q != NULL) {
            (void)xQueueReceive(s_boot_q, &n, pdMS_TO_TICKS(10));
            while (xQueueReceive(s_boot_q, &n, 0) == pdTRUE) {
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }

        int64_t now = esp_timer_get_time();
        raw_down = (gpio_get_level(BOOT_GPIO) == 0);
        if (raw_down != candidate_down) {
            candidate_down = raw_down;
            candidate_since_us = now;
        }
        if (candidate_down != stable_down && now - candidate_since_us >= 20000) {
            stable_down = candidate_down;
            if (stable_down) {
                ESP_LOGI(TAG, "BOOT 按下确认：level=0 pending=%d", pending_click ? 1 : 0);
                press_start_us = now;
                long_fired = false;
                this_is_double = pending_click &&
                                 now - first_click_us < DOUBLE_CLICK_WINDOW_US;
                if (pending_click && !this_is_double) {
                    pending_click = false;
                    boot_post_intent(INTENT_PTT, "短按(超时补发)");
                }
            } else {
                ESP_LOGI(TAG, "BOOT 松开确认：按下时长=%lldms",
                         (long long)((now - press_start_us) / 1000));
                if (long_fired) {
                    pending_click = false;
                    this_is_double = false;
                } else if (this_is_double) {
                    pending_click = false;
                    this_is_double = false;
                    boot_post_intent(INTENT_ROTATE_DISPLAY, "双击旋转");
                } else {
                    pending_click = true;
                    first_click_us = now;
                    ESP_LOGI(TAG, "BOOT 短按已记录，等待 %.0f ms 双击窗口（双击=旋转，超时=PTT）",
                             DOUBLE_CLICK_WINDOW_US / 1000.0);
                }
            }
        }

        now = esp_timer_get_time();
        if (stable_down && !long_fired &&
            now - press_start_us >= (int64_t)LONG_PRESS_MS * 1000) {
            long_fired = true;
            pending_click = false;
            this_is_double = false;
            boot_post_intent(INTENT_ALERT_DEMO, "长按3s");
        } else if (!stable_down && pending_click &&
                   now - first_click_us >= DOUBLE_CLICK_WINDOW_US) {
            pending_click = false;
            boot_post_intent(INTENT_PTT, "短按(单击)");
        }
    }
}

static void boot_key_init(void)
{
    gpio_config_t io = {
        .intr_type = GPIO_INTR_NEGEDGE,
        .mode = GPIO_MODE_INPUT,
        .pin_bit_mask = 1ULL << BOOT_GPIO,
        .pull_down_en = 0,
        .pull_up_en = 1,
    };
    esp_err_t gpio_ret = gpio_config(&io);
    if (gpio_ret != ESP_OK) {
        ESP_LOGE(TAG, "BOOT GPIO%d 配置失败：%s（PTT 不可用）",
                 (int)BOOT_GPIO, esp_err_to_name(gpio_ret));
    }
    s_boot_q = xQueueCreate(4, sizeof(uint32_t));
    if (s_boot_q == NULL) {
        ESP_LOGE(TAG, "BOOT 事件队列创建失败（PTT 不可用）");
        return;
    }
    ESP_LOGI(TAG, "BOOT 按键初始化：GPIO%d 上拉输入，当前电平=%d",
             (int)BOOT_GPIO, gpio_get_level(BOOT_GPIO));
    /* UI 核：按键回调只投意图，和 UI 一起留在 Core 0 */
    if (hmi_task_create_psram(boot_task, "boot_task", 2560, NULL, 6, NULL,
                              HMI_UI_CORE) != pdPASS) {
        ESP_LOGW(TAG, "boot_task 创建失败（BOOT 键降级，不重启）");
    } else {
        ESP_LOGI("tasks", "boot_task: core=%d prio=6 stack=psram", HMI_UI_CORE);
    }
    esp_err_t isr_ret = gpio_install_isr_service(0);
    if (isr_ret == ESP_OK || isr_ret == ESP_ERR_INVALID_STATE) {
        s_gpio_isr_service_ready = true;
    }
    if (isr_ret != ESP_OK && isr_ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "gpio isr service install failed");
    }
    esp_err_t add_ret = gpio_isr_handler_add(BOOT_GPIO, boot_isr, NULL);
    if (add_ret != ESP_OK) {
        ESP_LOGE(TAG, "BOOT GPIO%d ISR 注册失败：%s（PTT 不可用）",
                 (int)BOOT_GPIO, esp_err_to_name(add_ret));
    } else {
        ESP_LOGI(TAG, "BOOT GPIO%d 下降沿 ISR 已注册", (int)BOOT_GPIO);
    }
}

/*---------------- AirPlay 接入：事件→意图，网络就绪→起服务 ----------------*/

/* 组件回调（组件内部任务上下文）：只投意图，不做重活 */
bool app_music_is_playing(void)
{
    return s_music_playing;
}

static void airplay_on_event(airplay_evt_t evt, int value, int value2, const char *text)
{
    switch (evt) {
    case AIRPLAY_EVT_SESSION_BEGIN: intent_post(INTENT_AIRPLAY_BEGIN, 0); break;
    case AIRPLAY_EVT_SESSION_END:   intent_post(INTENT_AIRPLAY_END, 0); break;
    case AIRPLAY_EVT_PLAYING:       intent_post(INTENT_AIRPLAY_PLAYING, 1); break;
    case AIRPLAY_EVT_PAUSED:        intent_post(INTENT_AIRPLAY_PLAYING, 0); break;
    case AIRPLAY_EVT_METADATA:      intent_post_text(INTENT_AIRPLAY_META, 0, text); break;
    case AIRPLAY_EVT_PROGRESS:      intent_post2(INTENT_AIRPLAY_PROGRESS, value, value2); break;
    default: break;
    }
}

/* 会话边界交给仲裁层：切 44.1k / 关麦克风 / 功放 */
static esp_err_t airplay_audio_begin(void) { return audio_out_airplay_begin(); }
static esp_err_t airplay_audio_end(void)   { return audio_out_airplay_end(); }
static esp_err_t airplay_audio_mute(bool mute) { return bsp_codec_mute_set(mute); }

static QueueHandle_t s_airplay_svc_q = NULL;
static volatile bool s_ota_quiescing;
static volatile bool s_airplay_want_running;
static int64_t s_airplay_next_retry_ms;

#define AP_SVC_STOP  0
#define AP_SVC_START 1
#define AP_SVC_RETRY_MS 5000

static void airplay_try_start_now(void)
{
    if (!s_airplay_want_running || s_ota_quiescing ||
        airplay_esp32_is_running()) {
        return;
    }
    esp_err_t err = airplay_esp32_start();
    if (err == ESP_OK) {
        s_airplay_next_retry_ms = 0;
        return;
    }
    s_airplay_next_retry_ms = esp_timer_get_time() / 1000 + AP_SVC_RETRY_MS;
    ESP_LOGW(TAG, "AirPlay 服务启动失败，%d ms 后重试（其余功能不受影响）：%s",
             AP_SVC_RETRY_MS, esp_err_to_name(err));
}

/* 独立任务起/停服务：PTP/HAP/mDNS/RTSP 初始化耗时较长，别卡住意图路由。
 * NET_DOWN 也必须在这里调用公共 airplay_esp32_stop()，不能在 mainTask 阻塞。 */
static void airplay_service_task(void *arg)
{
    (void)arg;
    uint8_t cmd;
    for (;;) {
        if (xQueueReceive(s_airplay_svc_q, &cmd, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (cmd == AP_SVC_STOP) {
                s_airplay_want_running = false;
                s_airplay_next_retry_ms = 0;
                if (airplay_esp32_is_running()) {
                    airplay_esp32_stop();
                    ESP_LOGW(TAG, "AirPlay 服务已因断网/OTA 停止（会话/RTSP/mDNS）");
                }
                continue;
            }
            s_airplay_want_running = true;
            s_airplay_next_retry_ms = 0;
            if (s_ota_quiescing || airplay_esp32_is_running()) continue;
            airplay_try_start_now();
            continue;
        }
        if (s_airplay_want_running && !s_ota_quiescing &&
            !airplay_esp32_is_running() &&
            esp_timer_get_time() / 1000 >= s_airplay_next_retry_ms) {
            airplay_try_start_now();
        }
    }
}

static void airplay_net_ready(bool up)
{
    if (s_airplay_svc_q) {
        if (up && s_ota_quiescing) return;
        s_airplay_want_running = up;
        if (up) s_airplay_next_retry_ms = 0;
        uint8_t cmd = up ? AP_SVC_START : AP_SVC_STOP;
        xQueueSend(s_airplay_svc_q, &cmd, 0);
    }
}

#if HMI_UI_STRESS
/* 压力测试：每 400ms 切一页（等价于连续滑屏），共 60 次 ≈ 24s。
 * 只投意图，不碰控件，符合 LVGL 单线程纪律。 */
static void ui_stress_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(6000));   /* 等 UI / AirPlay 服务起完 */
    ESP_LOGI(TAG, "UI stress: start 60 switches");
    int page = 0;
    for (int i = 0; i < 60; i++) {
        page = (page + 1) % 4;   /* 0=首页 1=音乐 2=快捷 3=米家 */
        intent_post(INTENT_NAV_PAGE, page);
        vTaskDelay(pdMS_TO_TICKS(400));
    }
    ESP_LOGI(TAG, "UI stress: 60 page switches done");
    vTaskDelete(NULL);
}
#endif

/* 远端音量轮询：AirPlay 的 SET_PARAMETER volume 只更新连接内的 Q15 值，
 * 没有事件回调，这里每 500ms 采样一次，变化就同步到「音量单一数据源」。 */
static void airplay_volume_task(void *arg)
{
    (void)arg;
    int last = -1;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        /* 只在会话进行中同步：空闲时 airplay_get_volume_q15() 返回的是
         * 「新客户端的默认 50%」，拿它覆盖本机音量会误改用户设置。 */
        if (!audio_out_airplay_active()) {
            last = -1;
            continue;
        }
        int vol = airplay_esp32_volume_percent();
        if (vol < 0 || vol == last) continue;
        last = vol;
        intent_post(INTENT_AIRPLAY_VOLUME, vol);
    }
}

static void airplay_init(void)
{
    led_audio_set_analytics_cb(audio_visual_airplay_feed);
    /* 仲裁层补一次初始化（app_main 开头已建好互斥锁，这里幂等） */
    ESP_ERROR_CHECK(audio_out_init());

    s_airplay_svc_q = xQueueCreate(2, sizeof(uint8_t));
    /* AirPlay 的两个辅助任务全部归音频核 */
    /* airplay_svc 会调用 hap_init()/audio_output_init() 读/写 NVS，必须使用
     * 内部 RAM 栈（Flash Cache 关闭期间 PSRAM 栈不可访问）。 */
    if (xTaskCreatePinnedToCore(airplay_service_task, "airplay_svc", 4096, NULL,
                                4, NULL, HMI_AUDIO_CORE) != pdPASS) {
        ESP_LOGW(TAG, "airplay_svc 任务创建失败（AirPlay 降级，不重启）");
    }
    if (hmi_task_create_psram(airplay_volume_task, "ap_vol", 2560, NULL, 3,
                              NULL, HMI_AUDIO_CORE) != pdPASS) {
        ESP_LOGW(TAG, "ap_vol 任务创建失败（仅音量同步降级，不重启）");
    }
    ESP_LOGI("tasks", "airplay_svc(internal)/ap_vol(psram): core=%d prio=4/3",
             HMI_AUDIO_CORE);

    const airplay_config_t cfg = {
        .i2s_tx_handle = bsp_i2s_get_tx_handle(),
        .audio_begin = airplay_audio_begin,
        .audio_end = airplay_audio_end,
        .audio_mute = airplay_audio_mute,
        .on_event = airplay_on_event,
    };
    esp_err_t err = airplay_esp32_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AirPlay 初始化失败：%s", esp_err_to_name(err));
    }
}

/* OTA 业务静默/恢复：暂停 AirPlay 服务与自动亮度采样、屏蔽新 PTT，恢复时重新拉起 AirPlay。 */
void app_ota_set_quiescing(bool quiesce)
{
    s_ota_quiescing = quiesce;
    if (quiesce) {
        s_airplay_want_running = false;
        s_airplay_next_retry_ms = 0;
        auto_als_notify_screen(true, false, false);
        if (s_airplay_svc_q) {
            uint8_t cmd = AP_SVC_STOP;
            xQueueSend(s_airplay_svc_q, &cmd, 0);
        }
        if (airplay_esp32_is_running()) airplay_esp32_stop();
        ESP_LOGW(TAG, "OTA quiescing: AirPlay/ALS/PTT paused");
    } else {
        auto_als_notify_screen(false, false, false);
        airplay_net_ready(true);
        ESP_LOGI(TAG, "OTA quiescing released");
    }
}

bool app_ota_is_quiescing(void)
{
    return s_ota_quiescing;
}

/*---------------- 意图路由器（mainTask 内）：(当前状态, 意图) → 动作 ----------------*/

static uint32_t s_voice_ui_gen;

static void alert_pause_airplay(void)
{
    /* audio_out 在同一把仲裁锁内完成停写、codec 切换与 PA 状态迁移。 */
    esp_err_t err = audio_out_airplay_pause();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AirPlay 告警暂停待重试：%s", esp_err_to_name(err));
    }
}

#define MOOD_PENDING_MAX_AGE_MS 30000LL

static struct {
    bool valid;
    int64_t at_ms;
    int valence_pm;
    int arousal_pm;
    char mood[64];
} s_pending_mood;

static void mood_dispatch(const char *mood, int valence_pm, int arousal_pm)
{
    ui_post_evt2(UI_EVT_EMOTION, valence_pm, arousal_pm, mood);
    char toast[64];
    snprintf(toast, sizeof(toast), "心情：%.48s", mood);
    ui_post_evt(UI_EVT_TOAST, 0, toast);
}

static void mood_flush_pending(void)
{
    if (!s_pending_mood.valid) return;
    s_pending_mood.valid = false;
    int64_t now_ms = esp_timer_get_time() / 1000;
    if (now_ms - s_pending_mood.at_ms > MOOD_PENDING_MAX_AGE_MS) {
        ESP_LOGI(TAG, "暂存情绪已过期（>%d ms），丢弃", (int)MOOD_PENDING_MAX_AGE_MS);
        return;
    }
    ESP_LOGI(TAG, "语音/告警回 IDLE，应用暂存情绪：mood=%s", s_pending_mood.mood);
    mood_dispatch(s_pending_mood.mood, s_pending_mood.valence_pm, s_pending_mood.arousal_pm);
}

static void alert_dismiss(void)
{
    tone_stop();
    audio_out_set_alert_override(false);            // 恢复告警前的本机硬件音量
    voice_ai_alert_end();                           // 解除语音告警抢占状态
    if (airplay_esp32_session_active() && !audio_out_airplay_active() && s_music_playing) {
        esp_err_t err = audio_out_airplay_begin();  // 会话仍在且音乐播放中：恢复 44.1kHz 输出
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "AirPlay 告警恢复失败：%s", esp_err_to_name(err));
            pa_en(0);
        }
    } else if (!audio_out_airplay_active()) {
        pa_en(0);
    }
    ui_post_evt(UI_EVT_ALERT_HIDE, 0, NULL);
    s_state = UI_STATE_IDLE;
    ui_post_evt(UI_EVT_STATE, s_state, NULL);
    mood_flush_pending();
    als_notify_screen_state();
}

static int clamp_brightness_percent(int v)
{
    if (v < 10) return 10;
    if (v > 100) return 100;
    return v;
}

/* mainTask 是唯一 LEDC 写入口（文档 §10.3）。 */
static void backlight_write(int value)
{
    s_brightness = clamp_brightness_percent(value);
    bsp_display_brightness_set(s_brightness);
    ui_post_evt(UI_EVT_BRIGHTNESS, s_brightness, NULL);
}

static void stop_auto_ramp(void)
{
    if (s_ramp_running) {
        esp_timer_stop(s_ramp_timer);
        s_ramp_running = false;
    }
}

/* 熄屏/屏保/告警：冻结在当前整数亮度，自动目标对齐，避免旧目标稍后回写。 */
static void freeze_auto_ramp(void)
{
    bool was_ramping = s_ramp_running;
    stop_auto_ramp();
    s_auto_target = s_brightness;
    s_brightness_mp = s_brightness * 1000;
    if (was_ramping) {
        auto_als_notify_pwm_busy(false);
    }
}

static void auto_ramp_to(int target)
{
    s_auto_target = clamp_brightness_percent(target);
    if (s_brightness_mp == s_auto_target * 1000) {
        freeze_auto_ramp();
        return;
    }
    if (!s_ramp_running) {
        auto_als_notify_pwm_busy(true);
        s_ramp_last_us = esp_timer_get_time();
        if (esp_timer_start_periodic(s_ramp_timer, 50 * 1000) == ESP_OK) {
            s_ramp_running = true;
        } else {
            /* 定时器异常时安全退化为一次写入，不把背光留在 0。 */
            s_brightness_mp = s_auto_target * 1000;
            backlight_write(s_auto_target);
            auto_als_notify_pwm_busy(false);
        }
    }
}

static void auto_ramp_step(void)
{
    if (!s_ramp_running) {
        return;
    }
    if (s_screen_off || s_state == UI_STATE_ALERT) {
        freeze_auto_ramp();
        return;
    }

    int64_t now = esp_timer_get_time();
    int64_t dt = now - s_ramp_last_us;
    if (dt < 0) dt = 0;
    if (dt > 200 * 1000) dt = 200 * 1000;      /* 卡顿后不瞬跳 */
    s_ramp_last_us = now;

    int target_mp = s_auto_target * 1000;
    int diff = target_mp - s_brightness_mp;
    if (diff == 0) {
        stop_auto_ramp();
        auto_als_notify_pwm_busy(false);
        return;
    }

    int rate = (diff > 0) ? CONFIG_HMI_AUTO_ALS_BRIGHTEN_RATE
                          : CONFIG_HMI_AUTO_ALS_DIM_RATE;
    int64_t step = (int64_t)rate * 1000 * dt / 1000000;
    if (step < 1) step = 1;

    if (llabs((long long)diff) <= step) {
        s_brightness_mp = target_mp;
    } else {
        s_brightness_mp += (diff > 0) ? (int)step : -(int)step;
    }

    int v = (s_brightness_mp + 500) / 1000;
    v = clamp_brightness_percent(v);
    if (v != s_brightness) {
        backlight_write(v);                     /* 整数百分比变化才写 LEDC/UI */
    }

    if (s_brightness_mp == target_mp) {
        stop_auto_ramp();
        auto_als_notify_pwm_busy(false);
    }
}

static void intent_router(const intent_t *it)
{
    if (it->type == INTENT_VOL_SET || it->type == INTENT_BRIGHTNESS_SET) {
        ESP_LOGI(TAG, "%s reached router: payload=%d screen_off=%d alert=%d",
                 it->type == INTENT_VOL_SET ? "INTENT_VOL_SET" : "INTENT_BRIGHTNESS_SET",
                 it->payload, s_screen_off, s_state == UI_STATE_ALERT);
    }

    /* 告警只拦截用户控制入口；网络/AirPlay/时钟/方向等后台状态仍须同步。 */
    if (s_state == UI_STATE_ALERT) {
        if (it->type == INTENT_ALERT_DISMISS || it->type == INTENT_PTT || it->type == INTENT_WAKE) {
            ESP_LOGI(TAG, "alert dismissed");
            alert_dismiss();
            return;
        }
        switch (it->type) {
        case INTENT_MUSIC_NEXT:
        case INTENT_MUSIC_PREV:
        case INTENT_MUSIC_TOGGLE:
        case INTENT_DEVICE_SET:
        case INTENT_VOL_SET:
        case INTENT_VOL_UP:
        case INTENT_VOL_DN:
        case INTENT_BRIGHTNESS_SET:
        case INTENT_NAV_PAGE:
        case INTENT_SHAKE:
        case INTENT_FLIP_DOWN:
        case INTENT_FLIP_UP:
        case INTENT_ALERT_DEMO:
        case INTENT_ALERT_REAL:
            return;
        default:
            break;                                 // 状态同步意图继续进入路由器
        }
    }

    switch (it->type) {
    case INTENT_WAKE:
    case INTENT_PTT: {
        const char *name = (it->type == INTENT_PTT) ? "INTENT_PTT" : "INTENT_WAKE";
        if (s_ota_quiescing) {
            ESP_LOGW(TAG, "%s 被 OTA quiescing 忽略", name);
            break;
        }
        ESP_LOGI(TAG, "%s -> voice_ai_ptt (state=%d)", name, (int)s_state);
        voice_ai_ptt();
        break;
    }

    case INTENT_VOICE_EVT: {
        if (s_state == UI_STATE_ALERT) break;
        if (it->generation < s_voice_ui_gen) {
            ESP_LOGD(TAG, "丢弃旧代际语音事件 gen=%u < %u",
                     (unsigned)it->generation, (unsigned)s_voice_ui_gen);
            break;
        }
        s_voice_ui_gen = it->generation;
        switch (it->payload) {
        case VOICE_UI_STATE:
            s_state = (ui_state_t)it->payload2;
            ui_post_evt(UI_EVT_STATE, s_state, NULL);
            if (s_state == UI_STATE_IDLE) mood_flush_pending();
            ESP_LOGI(TAG, "voice UI state -> %d gen=%u", (int)s_state,
                     (unsigned)it->generation);
            break;
        case VOICE_UI_SUBTITLE:
            ui_post_evt2(UI_EVT_SUBTITLE, it->payload2, 0, it->text);
            break;
        case VOICE_UI_TOAST:
            ui_post_evt(UI_EVT_TOAST, 0, it->text);
            break;
        case VOICE_UI_FAILED:
            ESP_LOGW(TAG, "voice UI failed: %s (gen=%u)",
                     it->text, (unsigned)it->generation);
            ui_post_evt(UI_EVT_VOICE_FAILED, 0, it->text);
            break;
        case VOICE_UI_RIPPLE:
            ui_post_evt(UI_EVT_RIPPLE, 0, NULL);
            break;
        default:
            break;
        }
        break;
    }

    case INTENT_MQTT_STATE:
        voice_ai_on_mqtt(it->payload != 0);
        break;

    case INTENT_FLIP_DOWN:
        freeze_auto_ramp();
        s_screen_off = true;
        s_flip_muted = true;
        voice_ai_on_flip(true);
        tone_set_muted(true);
        tone_stop();
        pa_en(0);
        bsp_display_backlight_off();
        ui_post_evt(UI_EVT_DISPLAY_OFF, 1, NULL);
        ui_post_evt(UI_EVT_TOAST, 0, "已静音");
        als_notify_screen_state();
        ESP_LOGI(TAG, "flip down: mute+screen off");
        break;

    case INTENT_FLIP_UP:
        if (!s_screen_off && !s_flip_muted) break;
        freeze_auto_ramp();
        s_screen_off = false;
        s_flip_muted = false;
        s_auto_target = s_brightness;
        s_brightness_mp = s_brightness * 1000;
        bsp_display_brightness_set(s_brightness);
        ui_post_evt(UI_EVT_DISPLAY_OFF, 0, NULL);
        tone_set_muted(false);
        if (audio_out_airplay_active()) pa_en(1);
        voice_ai_on_flip(false);
        ui_post_evt(UI_EVT_TOAST, 0, "取消静音");
        auto_als_notify_output(s_brightness);
        als_notify_screen_state();
        break;

    case INTENT_PICKUP:
        if (s_screen_off) break;                     // 朝下熄屏时敲击/搬动不亮屏
        freeze_auto_ramp();
        s_auto_target = s_brightness;
        s_brightness_mp = s_brightness * 1000;
        bsp_display_brightness_set(s_brightness);     // 背光恢复/拿起
        auto_als_notify_output(s_brightness);
        als_notify_screen_state();
        break;

    case INTENT_SHAKE:
        /* 摇晃 = 下一首（只在音乐页生效，防误触）。
         * AirPlay 会话中 INTENT_MUSIC_NEXT 会转到 DACP，这里不再提前 break。 */
        if (ui_hd_home_current_page() == 1 /* UI_QH_PAGE_MUSIC */) {
            intent_post(INTENT_MUSIC_NEXT, 0);
        }
        break;

    case INTENT_MUSIC_NEXT:
        if (airplay_esp32_remote_next()) {
            /* 会话中：只发 DACP，不覆盖手机推来的真实曲名 */
            ui_post_evt(UI_EVT_TOAST, 0, "下一首");
        } else {
            ui_post_evt(UI_EVT_TOAST, 0, "下一首");
        }
        break;

    case INTENT_MUSIC_PREV:
        if (airplay_esp32_remote_prev()) {
            ui_post_evt(UI_EVT_TOAST, 0, "上一首");
        } else {
            ui_post_evt(UI_EVT_TOAST, 0, "上一首");
        }
        break;

    case INTENT_MUSIC_TOGGLE:
        if (airplay_esp32_remote_play_pause()) {
            /* DACP 已发：手机端通常不会回 RTSP PLAYING/PAUSED，
             * 本地乐观翻转一次，保证按钮立即响应。 */
            s_music_playing = !s_music_playing;
            ui_post_evt(UI_EVT_MUSIC_PLAYING, s_music_playing, NULL);
            ui_post_evt(UI_EVT_TOAST, 0, s_music_playing ? "播放" : "暂停");
        } else if (airplay_esp32_session_active()) {
            /* 会话中但没有 DACP：组件已退化为本机静音，并会回发 PLAYING/PAUSED */
            ui_post_evt(UI_EVT_TOAST, 0, "已切换静音");
        } else {
            s_music_playing = !s_music_playing;
            ui_post_evt(UI_EVT_MUSIC_PLAYING, s_music_playing, NULL);
            ui_post_evt(UI_EVT_TOAST, 0, s_music_playing ? "播放" : "暂停");
        }
        break;

    case INTENT_ALERT_DEMO:
    case INTENT_ALERT_REAL:
        freeze_auto_ramp();
        s_screen_off = false;                        // 安全告警可打断翻转静音/熄屏
        if (s_flip_muted) tone_set_muted(false);
        s_flip_muted = false;
        bsp_display_brightness_set(s_brightness);
        ui_post_evt(UI_EVT_DISPLAY_OFF, 0, NULL);
        voice_ai_alert_begin();
        tone_stop();
        if (audio_out_airplay_active()) {
            alert_pause_airplay();                  // 保留锚点，恢复时自动追上实时位置
        }
        audio_out_set_alert_override(true);          // 先确认停写，再把警笛拉到最大音量
        s_state = UI_STATE_ALERT;
        ui_post_evt(UI_EVT_STATE, s_state, NULL);
        ui_post_evt(UI_EVT_ALERT_SHOW, 0,
                    it->type == INTENT_ALERT_REAL ? it->text : NULL);
        tone_play(TONE_SIREN);                      // 停写重试期间也不能撤销警笛命令
        auto_als_notify_output(s_brightness);
        als_notify_screen_state();
        ESP_LOGI(TAG, "-> ALERT");
        break;

    case INTENT_ALERT_DISMISS:
        break;   // 非告警态忽略

    case INTENT_VOL_SET:
    case INTENT_VOL_UP:
    case INTENT_VOL_DN: {
        int v = s_volume;
        if (it->type == INTENT_VOL_SET) v = it->payload;
        else if (it->type == INTENT_VOL_UP) v += 10;
        else v -= 10;
        if (v > 100) v = 100;
        if (v < 0) v = 0;
        s_volume = v;
        audio_out_set_hw_volume(v);                   // 真实调 ES8311（经仲裁层，会话中不重复衰减）
        if (audio_out_airplay_active()) airplay_esp32_set_local_volume(v);
        ui_post_evt(UI_EVT_VOLUME, v, NULL);          // 音乐页与快捷面板音量同步
        if (v == 0) {
            ui_post_evt(UI_EVT_TOAST, 0, "已静音");
        }
        break;
    }

    case INTENT_BRIGHTNESS_SET:
        stop_auto_ramp();
        s_brightness = clamp_brightness_percent(it->payload);
        s_brightness_mp = s_brightness * 1000;
        s_auto_target = s_brightness;
        /* 人工命令：每次拖动/松手都把自动 hold 顺延到 now + N（单调时钟）。 */
        s_manual_hold_until_us = esp_timer_get_time() +
            (int64_t)CONFIG_HMI_AUTO_ALS_MANUAL_HOLD_MIN * 60LL * 1000 * 1000;
        /* 能拖到亮度滑条就说明用户正在看屏；清掉可能残留的状态，避免写入被静默跳过。 */
        if (s_screen_off) {
            s_screen_off = false;
            ui_post_evt(UI_EVT_DISPLAY_OFF, 0, NULL);
        }
        bsp_display_brightness_set(s_brightness);
        ui_post_evt(UI_EVT_BRIGHTNESS, s_brightness, NULL);
        auto_als_notify_manual(s_brightness);
        als_notify_screen_state();
        ESP_LOGI(TAG, "manual brightness=%d, auto hold %d min",
                 s_brightness, CONFIG_HMI_AUTO_ALS_MANUAL_HOLD_MIN);
        break;

    case INTENT_NAV_PAGE:
        ui_post_evt(UI_EVT_NAV, it->payload, NULL);
        break;

    case INTENT_DEVICE_SET: {
        mijia_req_result_t r = mijia_request_power(it->payload, it->payload2 != 0,
                                                   it->generation);
        const char *msg = NULL;
        switch (r) {
        case MIJIA_REQ_OK:
            break;
        case MIJIA_REQ_PENDING:
            msg = "上一指令执行中";
            break;
        case MIJIA_REQ_OFFLINE:
        case MIJIA_REQ_DISABLED:
            msg = "控制服务离线";
            break;
        case MIJIA_REQ_STALE:
            msg = "设备状态已更新";
            break;
        case MIJIA_REQ_NO_DEVICE:
            msg = "设备不存在";
            break;
        case MIJIA_REQ_NO_STATE:
            msg = "状态待同步";
            break;
        case MIJIA_REQ_PUBLISH_FAIL:
            msg = "发送失败";
            break;
        default:
            msg = "控制失败";
            break;
        }
        if (msg) {
            ui_post_evt(UI_EVT_DEVICE_RESULT, 0, msg);
        }
        break;
    }

    case INTENT_EMOTION:
        ui_post_evt(UI_EVT_EMOTION, 0, it->text);     // 小智协议字符串直达表情映射
        break;

    case INTENT_MOOD:
        if (s_state == UI_STATE_IDLE) {
            mood_dispatch(it->text, it->payload, it->payload2);
        } else {
            s_pending_mood.valid = true;
            s_pending_mood.at_ms = esp_timer_get_time() / 1000;
            s_pending_mood.valence_pm = it->payload;
            s_pending_mood.arousal_pm = it->payload2;
            snprintf(s_pending_mood.mood, sizeof(s_pending_mood.mood),
                     "%s", it->text);
            ESP_LOGI(TAG, "state=%d 非 IDLE，暂存情绪 mood=%s（回 IDLE 后应用）",
                     (int)s_state, s_pending_mood.mood);
        }
        break;

    /*---------------- 网络：Wi-Fi 状态与 SNTP 对时 ----------------*/
    case INTENT_NET_UP: {
        s_online = true;
        voice_ai_on_net(true);
        wifi_net_status_t st;
        wifi_net_get_status(&st);
        char info[64];
        snprintf(info, sizeof(info), "%s|%s", st.ssid, st.ip);
        ui_post_evt(UI_EVT_NET_STATE, 1, info);       // 小脸与设备页同步在线状态
        ui_post_evt(UI_EVT_TOAST, 0, "已联网");
        ESP_LOGI(TAG, "net up: %s ip=%s rssi=%d", st.ssid, st.ip, it->payload);
        home_model_set_wifi(true);
        mijia_service_on_net(true);                    // MQTT 重连并重订阅
        airplay_net_ready(true);                       // 有 IP 了：拉起 AirPlay 服务（RTSP + mDNS）
        break;
    }

    case INTENT_NET_DOWN:
        s_online = false;
        voice_ai_on_net(false);
        ui_post_evt(UI_EVT_NET_STATE, 0, "");         // 离线态：点变灰、设置页显示"重连中"
        ui_post_evt(UI_EVT_TOAST, 0, "重连中");
        home_model_set_wifi(false);                    // MQTT/butler/bridge 健康位各自降级
        mijia_service_on_net(false);                   // 停发布、pending→unknown
        airplay_net_ready(false);                      // 服务任务里 stop，不阻塞 mainTask
        ESP_LOGW(TAG, "net down (reason %d)", it->payload);
        break;

    case INTENT_TIME_SYNCED:
        ui_post_evt(UI_EVT_TIME_SYNCED, 1, NULL);     // 假时钟无缝切真实时间
        ESP_LOGI(TAG, "clock switched to real time");
        break;

    /*---------------- AirPlay 会话（airplay_esp32 组件经 airplay_on_event 投递） ----------------*/
    case INTENT_AIRPLAY_BEGIN:
        if (s_state == UI_STATE_ALERT) {
            /* 告警期间新接入的会话只保留网络状态；解除后再恢复 44.1kHz。 */
            if (audio_out_airplay_active()) alert_pause_airplay();
            pa_en(1);
            tone_play(TONE_SIREN);
        }
        s_music_playing = true;
        ui_post_evt(UI_EVT_AIRPLAY, 1, NULL);
        ui_post_evt(UI_EVT_MUSIC_PLAYING, 1, NULL);
        ui_post_evt(UI_EVT_TOAST, 0, "已连接");
        ESP_LOGI(TAG, "airplay session begin");
        break;

    case INTENT_AIRPLAY_END:
        s_music_playing = false;
        ui_post_evt(UI_EVT_AIRPLAY, 0, NULL);
        ui_post_evt(UI_EVT_MUSIC_PLAYING, 0, NULL);
        ui_post_evt(UI_EVT_TOAST, 0, "已断开");
        audio_out_set_hw_volume(s_volume);            // 硬件音量回到本机单一数据源
        if (s_state == UI_STATE_ALERT) {
            pa_en(1);                                // 会话结束不得覆盖告警 PA 状态
            tone_play(TONE_SIREN);                   // 补命令可打断并重启仍在循环的警笛
        }
        ESP_LOGI(TAG, "airplay session end");
        break;

    case INTENT_AIRPLAY_PLAYING:
        s_music_playing = (it->payload != 0);
        ui_post_evt(UI_EVT_MUSIC_PLAYING, s_music_playing, NULL);
        if (!s_music_playing) {
            /* AirPlay 仅暂停、RTSP 会话未断：组件默认保持 audio_out_airplay_active=true
             * 且 I2S 仍为 44.1kHz，会永久挡住唤醒麦克风。收回本地输出并切回 16kHz/开麦。 */
            if (audio_out_airplay_active() && s_state != UI_STATE_ALERT) {
                alert_pause_airplay();
                ESP_LOGI(TAG, "AirPlay 暂停（会话保留）：收回本地音频输出，释放麦克风给唤醒监听");
            }
        } else if (airplay_esp32_session_active() && !audio_out_airplay_active() &&
                   s_state != UI_STATE_ALERT) {
            esp_err_t err = audio_out_airplay_begin();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "AirPlay 恢复播放重新激活输出失败：%s", esp_err_to_name(err));
            }
        }
        break;

    case INTENT_AIRPLAY_VOLUME:
        /* 远端音量只改本机「音量单一数据源」与 UI：实际衰减由 AirPlay 侧软件增益完成，
         * 这里再写 ES8311 会二次衰减（详见 README 的 AirPlay 章节）。 */
        if (it->payload != s_volume) {
            s_volume = it->payload;
            if (s_volume < 0) s_volume = 0;
            if (s_volume > 100) s_volume = 100;
            ui_post_evt(UI_EVT_VOLUME, s_volume, NULL);
        }
        break;

    case INTENT_AIRPLAY_META:
        if (it->text[0]) {
            ui_post_evt(UI_EVT_MUSIC_META, 0, it->text);
        }
        break;

    case INTENT_AIRPLAY_PROGRESS:
        /* 真实进度：位置/时长 → 音乐页进度条（每秒本地插值，事件到达即校正） */
        ui_post_evt2(UI_EVT_MUSIC_PROGRESS, it->payload, it->payload2, NULL);
        break;

    /*---------------- 屏幕方向（姿态自动旋转） ----------------*/
    case INTENT_ROTATE: {
        int deg = it->payload;
        if (deg != 0 && deg != 180) break;     // 90/270 不支持
        esp_err_t err = bsp_display_set_rotation(deg);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "rotate %d failed: %s", deg, esp_err_to_name(err));
        } else {
            ui_post_evt(UI_EVT_DISPLAY_ROTATION, deg, NULL);
        }
        /* 不弹 Toast：转屏本身是自解释的；校准时另有「方向已校准」提示 */
        break;
    }

    case INTENT_ROTATE_DISPLAY:
        ESP_LOGI(TAG, "INTENT_ROTATE_DISPLAY -> orientation_flip（关闭自动旋转）");
        orientation_set_auto(false);
        orientation_flip();
        ui_post_evt(UI_EVT_AUTO_ROTATE, 0, NULL);
        break;

    case INTENT_ORIENT_CALIBRATE: {
        esp_err_t err = orientation_calibrate();
        if (err == ESP_OK) {
            ui_post_evt(UI_EVT_ORIENT_CALIBRATED, 1, NULL);
            ui_post_evt(UI_EVT_TOAST, 0, "已校准");
        } else {
            ui_post_evt(UI_EVT_TOAST, 0, "校准失败");
            ESP_LOGW(TAG, "orient calibrate failed: %s", esp_err_to_name(err));
        }
        break;
    }

    case INTENT_AUTO_ROTATE_SET:
        orientation_set_auto(it->payload != 0);
        ui_post_evt(UI_EVT_AUTO_ROTATE, orientation_get_auto(), NULL);
        ui_post_evt(UI_EVT_TOAST, 0,
                    orientation_get_auto() ? "自动旋转 · 已开启" : "自动旋转 · 已关闭");
        break;

    /*---------------- 摄像头环境光：自动目标与限速斜坡 ----------------*/
    case INTENT_AUTO_BRIGHTNESS_TARGET:
        /* 路由端最终仲裁：采样后、事件到达前用户已手动调光/熄屏/进屏保/告警，
         * 或用户在快捷控制页关掉自动亮度，一律丢弃旧目标。 */
        if (!s_auto_brightness_enabled) {
            ESP_LOGD(TAG, "auto target %d dropped (user off)", it->payload);
            auto_als_notify_output(s_brightness);
            break;
        }
        if (s_screen_off || s_state == UI_STATE_ALERT) {
            ESP_LOGD(TAG, "auto target %d dropped (screen state)", it->payload);
            auto_als_notify_output(s_brightness);
            break;
        }
        if (esp_timer_get_time() < s_manual_hold_until_us) {
            ESP_LOGD(TAG, "auto target %d dropped (manual hold)", it->payload);
            auto_als_notify_output(s_brightness);
            break;
        }
        auto_ramp_to(it->payload);
        break;

    case INTENT_T_BACKLIGHT_RAMP:
        auto_ramp_step();
        break;

    case INTENT_AUTO_BRIGHTNESS_SET:
        s_auto_brightness_enabled = it->payload != 0;
        freeze_auto_ramp();
        auto_als_notify_output(s_brightness);
        ui_post_evt(UI_EVT_AUTO_BRIGHTNESS, s_auto_brightness_enabled, NULL);
        ESP_LOGI(TAG, "auto brightness %s", s_auto_brightness_enabled ? "on" : "off");
        break;

    default:
        break;
    }
}

/*---------------- 真机帧率实测（CONFIG_LV_USE_PERF_MONITOR 开时启用） ----------------*/
#if CONFIG_LV_USE_PERF_MONITOR
static void fps_log_cb(void *arg)
{
    (void)arg;
    ESP_LOGI("perf", "fps_5s=%u", (unsigned)lv_refr_get_fps_avg());
    lv_refr_reset_fps_counter();   /* 读数后清零，下一次输出=最近 5s 窗口均值 */
}
#endif

/*---------------- 入口 ----------------*/

void app_main(void)
{
    /* 0. 总线队列先行（外设任务建起来后随时可投意图）；
     *    音频仲裁层（互斥锁）也必须早于提示音任务，否则开机头几声提示音会被丢弃 */
    intent_bus_init();
    home_model_init();
    ESP_ERROR_CHECK(audio_out_init());
    orientation_init();   /* 读 NVS 里的「自动旋转」开关（默认开） */

    /* 1. 外设：I2C 总线 → IO 扩展 → IMU → 音频 codec（ES8311+ES7210） */
    ESP_ERROR_CHECK(bsp_i2c_init());
    pca9557_init();
    dvp_pwdn(1);              // 摄像头断电省电（demo 不用）
    qmi8658_init();
    ESP_ERROR_CHECK(bsp_codec_init());

    /* 2. 显示 + LVGL（esp_lvgl_port） */
    bsp_lvgl_start();

    /* 3. UI（LVGL 单线程纪律：建控件在 lvgl_port_lock 内） */
    if (lvgl_port_lock(0)) {
        int64_t t_assets = esp_timer_get_time();
        esp_err_t asset_err = asset_store_init(); /* LittleFS 挂载并选定当前槽资源 bank */
        ESP_LOGI(TAG, "[init] asset_store: %s (%lld ms)", esp_err_to_name(asset_err),
                 (long long)((esp_timer_get_time() - t_assets) / 1000));
        int64_t t_fonts = esp_timer_get_time();
        esp_err_t font_err = ui_fonts_init(); /* 失败退回内嵌 20 号小字库 */
        ESP_LOGI(TAG, "[init] ui_fonts: %s (%lld ms)", esp_err_to_name(font_err),
                 (long long)((esp_timer_get_time() - t_fonts) / 1000));
        int64_t t_bmfont = esp_timer_get_time();
        int bm_err = ui_bitmap_font_load(); /* 失败退回内嵌 ASCII 小字库/占位 */
        ESP_LOGI(TAG, "[init] bitmap_font: code=%d (%lld ms)", bm_err,
                 (long long)((esp_timer_get_time() - t_bmfont) / 1000));
        ui_theme_init();
        lv_obj_t *scr = lv_scr_act();
        /* 青花瓷四页是唯一 UI；自绘帧缓冲分配失败时记录错误，不再回退旧三页。 */
        int64_t t_ui = esp_timer_get_time();
        if (!ui_hd_home_create(scr)) {
            ESP_LOGE(TAG, "Qinghua 4-page UI create failed");
        }
        ESP_LOGI(TAG, "[init] ui_hd_home_create done (%lld ms)",
                 (long long)((esp_timer_get_time() - t_ui) / 1000));
        ui_alert_init();
        ui_toast_init();
        ui_intent_start_drain();
        ui_post_evt(UI_EVT_NET_STATE, 0, "");          // ui_evt 由 LVGL 任务 drain
        ui_post_evt(UI_EVT_VOLUME, s_volume, NULL);
        ui_post_evt(UI_EVT_BRIGHTNESS, s_brightness, NULL);
        ui_post_evt(UI_EVT_AUTO_BRIGHTNESS, s_auto_brightness_enabled, NULL);
        ui_post_evt(UI_EVT_AUTO_ROTATE, orientation_get_auto(), NULL);
        ui_post_evt(UI_EVT_DISPLAY_ROTATION, orientation_get_angle(), NULL);
        ESP_LOGI(TAG, "[mem] ui built (qinghua): internal=%u B (largest %u B) PSRAM=%u B (largest %u B)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        lvgl_port_unlock();
    }

    /* 3b. OTA 管理器优先创建：放在 ALS/语音/MQTT 等任务之前，保证 12KB 内部
     * 栈任务一定能建起来（OTA 下载运行时需要内部栈执行 Flash/NVS 擦写）。
     * 此时 LittleFS/字体/资源已挂载，PENDING_VERIFY 首启自检可立即运行。 */
    if (ota_manager_init() != ESP_OK) {
        ESP_LOGE(TAG, "ota_manager_init failed（OTA 降级，不重启）");
    } else {
        ESP_LOGI(TAG, "[mem] ota task created: internal=%u B (largest %u B) PSRAM=%u B",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    }

    /* 4. 提示音 / BOOT 键 / 手势 / 流程定时器 */
    tone_gen_init();
    boot_key_init();
    gesture_start();
    timers_init();

    /* 摄像头环境光服务：只建任务，不阻塞开机；首次采样在 1s 稳定 + 3s 周期后。
     * 失败静默降级，不影响 UI/音频/AirPlay。 */
    if (auto_als_start() != ESP_OK) {
        ESP_LOGW(TAG, "auto_als 启动失败（自动亮度不可用，手动亮度照常）");
    }
    als_notify_screen_state();

    /* 5. Wi-Fi + SNTP（异步：连上才投 INTENT_NET_UP，不阻塞 UI 上线） */
    ESP_LOGI(TAG, "[mem] before wifi: internal=%u B (largest %u B) PSRAM=%u B (largest %u B)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    if (wifi_net_start() != ESP_OK) {
        ESP_LOGE(TAG, "wifi_net_start failed, 离线运行");
    }
    ESP_LOGI(TAG, "[mem] wifi started: internal=%u B (largest %u B) PSRAM=%u B (largest %u B)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));

    /* 6. AirPlay 2 接收器（拿 BSP 的 I2S TX 句柄；服务等拿到 IP 后再起） */
    airplay_init();

    /* 6b. 语音 AI 链路任务（队列/MQTT reply 入口需早于网络服务启动） */
    if (!voice_ai_start()) {
        ESP_LOGW(TAG, "语音 AI 链路初始化失败，PTT 不可用");
    }
    if (!wake_word_start()) {
        ESP_LOGW(TAG, "唤醒词任务启动失败，仍可使用 BOOT 短按 PTT");
    }
    /* 6c. 首页网络服务：Host 未配置时静默降级，不影响 UI/音频/AirPlay。
     * 两个任务只更新 home_model，绝不在绘制线程做 HTTP/MQTT。 */
    if (!mijia_service_start()) {
        ESP_LOGW(TAG, "米家 MQTT 未启动（离线降级；检查 HMI_CHOBIST_HOST 或内存日志）");
    }
    if (!butler_service_start()) {
        ESP_LOGW(TAG, "butler HTTP 未启动（检查 HMI_CHOBIST_HOST 配置）");
    }

#if CONFIG_HMI_ORIENT_SELFTEST
    orientation_selftest_start();   /* 10s 后自动 0→180→0，验证旋转链路 */
#endif

#if CONFIG_HMI_AUDIO_SELFTEST
    /* 开机自检：把 AirPlay 会话开始时的采样率切换顺序跑一遍并打印结果，
     * 让"能不能出声"这件事在串口日志里就有确定答案。 */
    audio_out_selftest();
#endif

    ESP_LOGI(TAG, "szpi_hmi_demo started");

#if HMI_UI_STRESS
    xTaskCreatePinnedToCore(ui_stress_task, "ui_stress", 4096, NULL, 2, NULL, HMI_UI_CORE);
    ESP_LOGI(TAG, "UI stress test enabled (60 page switches)");
#endif

#if CONFIG_LV_USE_PERF_MONITOR
    /* 真机帧率实测：每 5s 串口输出一次 LVGL 平均帧率 */
    const esp_timer_create_args_t fargs = { .callback = fps_log_cb, .name = "fpslog" };
    esp_timer_handle_t s_fps_timer;
    ESP_ERROR_CHECK(esp_timer_create(&fargs, &s_fps_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_fps_timer, 5 * 1000 * 1000));
#endif
    /* 7. 意图路由主循环 */
    intent_t it;
    for (;;) {
        if (intent_receive(&it, portMAX_DELAY)) {
            intent_router(&it);
        }
    }
}
