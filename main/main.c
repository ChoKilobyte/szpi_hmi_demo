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

/*---------------- 流程定时器（超时把意图投回总线，状态机全在路由器一处） ----------------*/
static esp_timer_handle_t s_listen_timer;   // 聆听 5s
static esp_timer_handle_t s_think_timer;    // 思考 1.5s
static esp_timer_handle_t s_speak_timer;    // 播报 1.6s（合成旋律时长）

static void timer_cb_listen(void *arg) { (void)arg; intent_post(INTENT_T_LISTEN_END, 0); }
static void timer_cb_think(void *arg)  { (void)arg; intent_post(INTENT_T_THINK_END, 0); }
static void timer_cb_speak(void *arg)  { (void)arg; intent_post(INTENT_T_SPEAK_END, 0); }

/* 只投事件：真正的 LEDC 写入仍在 mainTask（文档 §10.3）。 */
static void timer_cb_ramp(void *arg)
{
    (void)arg;
    intent_post(INTENT_T_BACKLIGHT_RAMP, 0);
}

static void timers_init(void)
{
    const esp_timer_create_args_t a1 = { .callback = timer_cb_listen, .name = "listen" };
    const esp_timer_create_args_t a2 = { .callback = timer_cb_think,  .name = "think" };
    const esp_timer_create_args_t a3 = { .callback = timer_cb_speak,  .name = "speak" };
    const esp_timer_create_args_t a4 = { .callback = timer_cb_ramp,   .name = "blramp" };
    ESP_ERROR_CHECK(esp_timer_create(&a1, &s_listen_timer));
    ESP_ERROR_CHECK(esp_timer_create(&a2, &s_think_timer));
    ESP_ERROR_CHECK(esp_timer_create(&a3, &s_speak_timer));
    if (esp_timer_create(&a4, &s_ramp_timer) != ESP_OK) {
        s_ramp_timer = NULL;      /* 退化为一次写入，不因自动亮度拖垮整机 */
        ESP_LOGW(TAG, "背光斜坡定时器创建失败，自动亮度改用直接限幅写入");
    }
}

static void arm(esp_timer_handle_t t, uint64_t ms)
{
    esp_timer_stop(t);
    ESP_ERROR_CHECK(esp_timer_start_once(t, ms * 1000));
}

/*---------------- 真实麦克风 RMS（聆听音量条的数据源，§3.4） ----------------*/
static TaskHandle_t s_mic_task = NULL;

static void mic_rms_task(void *arg)
{
    (void)arg;
    int16_t buf[512];   // 256 帧立体声 ≈ 16ms
    uint8_t block = 0;
    for (;;) {
        /* 读失败（如 AirPlay 会话期间录音口被关闭）时退让，别空转烧 CPU */
        if (bsp_get_feed_data(true, buf, sizeof(buf)) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        int64_t acc = 0;
        for (int i = 0; i < 256; i++) {
            int32_t v = buf[2 * i];     // 取左通道
            acc += v * v;
        }
        int rms = (int)sqrt((double)(acc / 256));
        int level = rms * 100 / 3000;   // 经验映射：说话声 → 0~100
        if (level > 100) level = 100;
        /* 每两个 16ms 读块投一次，RMS 刷新约 32ms（≤31fps）。 */
        if ((block++ & 1) == 0) ui_post_evt(UI_EVT_RMS, level, NULL);
    }
}

static void mic_rms_start(void)
{
    if (s_mic_task == NULL) {
        /* 音频核：与 AirPlay 播放同核，避免读麦克风时打断 UI */
        xTaskCreatePinnedToCore(mic_rms_task, "mic_rms", 4096, NULL, 5, &s_mic_task,
                                HMI_AUDIO_CORE);
        ESP_LOGI("tasks", "mic_rms: core=%d prio=5", HMI_AUDIO_CORE);
    }
}

static void mic_rms_stop(void)
{
    if (s_mic_task) {
        vTaskDelete(s_mic_task);   // 阻塞在 I2S 读里也没关系，驱动与任务无耦合
        s_mic_task = NULL;
        ui_post_evt(UI_EVT_RMS, 0, NULL);
    }
}

/*---------------- BOOT 键（GPIO0 上拉，下降沿中断；短按=PTT，长按3s=告警演示） ----------------*/
#define BOOT_GPIO        GPIO_NUM_0
#define LONG_PRESS_MS    3000

static QueueHandle_t s_boot_q = NULL;

static void IRAM_ATTR boot_isr(void *arg)
{
    (void)arg;
    uint32_t n = 1;
    xQueueSendFromISR(s_boot_q, &n, NULL);
}

static void boot_task(void *arg)
{
    (void)arg;
    uint32_t n;
#if CONFIG_HMI_ORIENT_DEBUG_CYCLE
    int64_t last_click_us = 0;
#endif
    for (;;) {
        if (xQueueReceive(s_boot_q, &n, portMAX_DELAY) != pdTRUE) continue;
        vTaskDelay(pdMS_TO_TICKS(30));                 // 消抖
        if (gpio_get_level(BOOT_GPIO) != 0) continue;  // 抖动，忽略

        int held_ms = 0;
        bool long_fired = false;
        while (gpio_get_level(BOOT_GPIO) == 0) {       // 等松开
            vTaskDelay(pdMS_TO_TICKS(50));
            held_ms += 50;
            if (!long_fired && held_ms >= LONG_PRESS_MS) {
                long_fired = true;
                intent_post(INTENT_ALERT_DEMO, 0);     // 长按 3s：告警演示
            }
        }
        if (!long_fired) {
#if CONFIG_HMI_ORIENT_DEBUG_CYCLE
            /* 调试：双击 BOOT 强制切 0°↔180°，用来验证旋转渲染/触摸同步。
             * 注意第一次点击仍会进聆听（PTT），这是调试开关打开时的预期行为。 */
            int64_t now = esp_timer_get_time();
            if (last_click_us != 0 && (now - last_click_us) < 400000) {
                last_click_us = 0;
                intent_post(INTENT_ROTATE_DEBUG_NEXT, 0);
                continue;
            }
            last_click_us = now;
#endif
            intent_post(INTENT_PTT, 0);                // 短按：PTT 进聆听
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
    gpio_config(&io);
    s_boot_q = xQueueCreate(4, sizeof(uint32_t));
    /* UI 核：按键回调只投意图，和 UI 一起留在 Core 0 */
    xTaskCreatePinnedToCore(boot_task, "boot_task", 2560, NULL, 6, NULL, HMI_UI_CORE);
    ESP_LOGI("tasks", "boot_task: core=%d prio=6", HMI_UI_CORE);
    esp_err_t isr_ret = gpio_install_isr_service(0);
    if (isr_ret == ESP_OK || isr_ret == ESP_ERR_INVALID_STATE) {
        s_gpio_isr_service_ready = true;
    }
    if (isr_ret != ESP_OK && isr_ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "gpio isr service install failed");
    }
    gpio_isr_handler_add(BOOT_GPIO, boot_isr, NULL);
}

/*---------------- AirPlay 接入：事件→意图，网络就绪→起服务 ----------------*/

/* 组件回调（组件内部任务上下文）：只投意图，不做重活 */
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

#define AP_SVC_STOP  0
#define AP_SVC_START 1

/* 独立任务起/停服务：PTP/HAP/mDNS/RTSP 初始化耗时较长，别卡住意图路由。
 * NET_DOWN 也必须在这里调用公共 airplay_esp32_stop()，不能在 mainTask 阻塞。 */
static void airplay_service_task(void *arg)
{
    (void)arg;
    uint8_t cmd;
    for (;;) {
        if (xQueueReceive(s_airplay_svc_q, &cmd, portMAX_DELAY) != pdTRUE) continue;

        if (cmd == AP_SVC_STOP) {
            if (airplay_esp32_is_running()) {
                airplay_esp32_stop();
                ESP_LOGW(TAG, "AirPlay 服务已因断网停止（会话/RTSP/mDNS）");
            }
            continue;
        }
        if (airplay_esp32_is_running()) continue;

        /* mDNS 广播依赖 IP：拿到 IP 后可能还要等 mDNS 栈就绪，重试几次 */
        esp_err_t err = ESP_FAIL;
        for (int i = 0; i < 5 && err != ESP_OK; i++) {
            err = airplay_esp32_start();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "AirPlay 服务启动失败，1s 后重试：%s", esp_err_to_name(err));
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "AirPlay 服务未能启动");
        }
    }
}

static void airplay_net_ready(bool up)
{
    if (s_airplay_svc_q) {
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
    xTaskCreatePinnedToCore(airplay_service_task, "airplay_svc", 4096, NULL, 4, NULL,
                            HMI_AUDIO_CORE);
    xTaskCreatePinnedToCore(airplay_volume_task, "ap_vol", 2560, NULL, 3, NULL,
                            HMI_AUDIO_CORE);
    ESP_LOGI("tasks", "airplay_svc/ap_vol: core=%d prio=4/3", HMI_AUDIO_CORE);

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

/*---------------- 意图路由器（mainTask 内）：(当前状态, 意图) → 动作 ----------------*/

static bool enter_listening(void)
{
    if (audio_out_airplay_active()) {
        ui_post_evt(UI_EVT_TOAST, 0, "音乐播放中暂不支持语音");
        return false;
    }
    if (s_state == UI_STATE_SPEAKING) {
        tone_stop();                              // barge-in：停播报
        esp_timer_stop(s_speak_timer);
    }
    s_state = UI_STATE_LISTENING;
    ui_post_evt(UI_EVT_STATE, s_state, NULL);
    ui_post_evt(UI_EVT_RIPPLE, 0, NULL);             // 绿色涟漪，不切页、不停音乐
    tone_play(TONE_DING);                            // “叮”
    mic_rms_start();                                 // 真实麦克风 RMS → 音量条
    arm(s_listen_timer, 5000);                       // 5s 静默窗口
    return true;
}

static void alert_pause_airplay(void)
{
    /* audio_out 在同一把仲裁锁内完成停写、codec 切换与 PA 状态迁移。 */
    esp_err_t err = audio_out_airplay_pause();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AirPlay 告警暂停待重试：%s", esp_err_to_name(err));
    }
}

static void alert_dismiss(void)
{
    tone_stop();
    audio_out_set_alert_override(false);            // 恢复告警前的本机硬件音量
    if (airplay_esp32_session_active()) {
        esp_err_t err = audio_out_airplay_begin();  // 会话仍在：恢复 44.1kHz 输出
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
    case INTENT_PTT:
        if (s_state == UI_STATE_IDLE || s_state == UI_STATE_SPEAKING) {
            if (enter_listening()) ESP_LOGI(TAG, "-> LISTENING");
        } else if (s_state == UI_STATE_LISTENING) {
            intent_post(INTENT_T_LISTEN_END, 0);      // 再按一下 = 说完
        }
        break;

    case INTENT_T_LISTEN_END:
        if (s_state != UI_STATE_LISTENING) break;
        mic_rms_stop();
        s_state = UI_STATE_THINKING;
        ui_post_evt(UI_EVT_STATE, s_state, NULL);
        arm(s_think_timer, 1500);
        ESP_LOGI(TAG, "-> THINKING");
        break;

    case INTENT_T_THINK_END:
        if (s_state != UI_STATE_THINKING) break;
        s_state = UI_STATE_SPEAKING;
        ui_post_evt(UI_EVT_STATE, s_state, NULL);
        ui_post_evt(UI_EVT_SUBTITLE, 0, "空调已开");
        ui_post_evt(UI_EVT_EMOTION, 0, "happy");
        tone_play(TONE_TTS);                          // 合成旋律当 TTS
        arm(s_speak_timer, 1600);
        ESP_LOGI(TAG, "-> SPEAKING");
        break;

    case INTENT_T_SPEAK_END:
        if (s_state != UI_STATE_SPEAKING) break;
        s_state = UI_STATE_IDLE;
        ui_post_evt(UI_EVT_STATE, s_state, NULL);
        ESP_LOGI(TAG, "-> IDLE");
        break;

    case INTENT_FLIP_DOWN:
        freeze_auto_ramp();
        s_screen_off = true;
        s_flip_muted = true;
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
        mic_rms_stop();
        esp_timer_stop(s_listen_timer);
        esp_timer_stop(s_think_timer);
        esp_timer_stop(s_speak_timer);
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

    /*---------------- 网络：Wi-Fi 状态与 SNTP 对时 ----------------*/
    case INTENT_NET_UP: {
        s_online = true;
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
        }
        /* 不弹 Toast：转屏本身是自解释的；校准时另有「方向已校准」提示 */
        break;
    }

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
        ui_post_evt(UI_EVT_AUTO_ROTATE, it->payload != 0, NULL);
        ui_post_evt(UI_EVT_TOAST, 0, it->payload ? "旋转开" : "旋转关");
        break;

    case INTENT_ROTATE_DEBUG_NEXT:
        orientation_force_next();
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
        ui_fonts_init();          /* 18 号中文字库 → ui_font_cn()；失败自动退回全字库 */
        ui_theme_init();
        lv_obj_t *scr = lv_scr_act();
        /* 青花瓷四页是唯一 UI；自绘帧缓冲分配失败时记录错误，不再回退旧三页。 */
        if (!ui_hd_home_create(scr)) {
            ESP_LOGE(TAG, "Qinghua 4-page UI create failed");
        }
        ui_alert_init();
        ui_toast_init();
        ui_intent_start_drain();
        ui_post_evt(UI_EVT_NET_STATE, 0, "");          // ui_evt 由 LVGL 任务 drain
        ui_post_evt(UI_EVT_VOLUME, s_volume, NULL);
        ui_post_evt(UI_EVT_BRIGHTNESS, s_brightness, NULL);
        ui_post_evt(UI_EVT_AUTO_BRIGHTNESS, s_auto_brightness_enabled, NULL);
        ESP_LOGI(TAG, "[mem] ui built (qinghua): internal=%u B (largest %u B) PSRAM=%u B",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        lvgl_port_unlock();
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
    ESP_LOGI(TAG, "[mem] before wifi: internal=%u B (largest %u B)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    if (wifi_net_start() != ESP_OK) {
        ESP_LOGE(TAG, "wifi_net_start failed, 离线运行");
    }
    ESP_LOGI(TAG, "[mem] wifi started: internal=%u B (largest %u B)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    /* 6. AirPlay 2 接收器（拿 BSP 的 I2S TX 句柄；服务等拿到 IP 后再起） */
    airplay_init();

    /* 6b. 首页网络服务：Host 未配置时静默降级，不影响 UI/音频/AirPlay。
     * 两个任务只更新 home_model，绝不在绘制线程做 HTTP/MQTT。 */
    if (!mijia_service_start()) {
        ESP_LOGW(TAG, "米家 MQTT 未启动（检查 HMI_CHOBIST_HOST 配置）");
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
