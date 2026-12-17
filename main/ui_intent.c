#include "ui_intent.h"

#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "home_model.h"
#include "ui_alert.h"
#include "ui_effects.h"
#include "ui_face.h"
#include "ui_hd_home.h"
#include "ui_theme.h"
#include "ui_toast.h"

static QueueHandle_t s_intent_q;
static QueueHandle_t s_ui_q;
static QueueHandle_t s_emotion_q;       /* 深度 1 + overwrite：新情绪覆盖旧情绪 */
static QueueHandle_t s_model_q;         /* 深度 1 + overwrite：只保留最新模型代际 */
static int64_t s_last_drain_us;
static int64_t s_last_report_us;
static int64_t s_max_gap_us;
static int s_last_mic;
static int s_last_output;
static bool s_ui_online;

void intent_bus_init(void)
{
    if (s_intent_q == NULL) s_intent_q = xQueueCreate(16, sizeof(intent_t));
    if (s_ui_q == NULL) s_ui_q = xQueueCreate(20, sizeof(ui_evt_t));
    if (s_emotion_q == NULL) s_emotion_q = xQueueCreate(1, sizeof(ui_evt_t));
    if (s_model_q == NULL) s_model_q = xQueueCreate(1, sizeof(uint32_t));
}

bool intent_post(intent_type_t type, int payload)
{
    return intent_post_text(type, payload, NULL);
}

bool intent_post_text(intent_type_t type, int payload, const char *text)
{
    return intent_post2_text(type, payload, 0, text);
}

bool intent_post2(intent_type_t type, int payload, int payload2)
{
    return intent_post2_text(type, payload, payload2, NULL);
}

bool intent_post2_text(intent_type_t type, int payload, int payload2, const char *text)
{
    if (s_intent_q == NULL) return false;
    intent_t it = { .type = type, .payload = payload, .payload2 = payload2,
                    .generation = 0, .text = {0} };
    if (text) {
        size_t n = strlen(text);
        if (n >= sizeof(it.text)) {
            n = sizeof(it.text) - 1;
            while (n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80) n--;
        }
        memcpy(it.text, text, n);
        it.text[n] = '\0';
    }
    return xQueueSend(s_intent_q, &it, 0) == pdTRUE;
}

bool intent_post_voice(int type, int payload, int payload2, uint32_t generation,
                       const char *text)
{
    if (s_intent_q == NULL) return false;
    intent_t it = {
        .type = (intent_type_t)type,
        .payload = payload,
        .payload2 = payload2,
        .generation = generation,
        .text = {0},
    };
    if (text) {
        size_t n = strlen(text);
        if (n >= sizeof(it.text)) {
            n = sizeof(it.text) - 1;
            while (n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80) n--;
        }
        memcpy(it.text, text, n);
        it.text[n] = '\0';
    }
    return xQueueSend(s_intent_q, &it, 0) == pdTRUE;
}

bool intent_post_device_set(int slot, bool desired, uint32_t generation)
{
    if (s_intent_q == NULL) return false;
    intent_t it = {
        .type = INTENT_DEVICE_SET,
        .payload = slot,
        .payload2 = desired ? 1 : 0,
        .generation = generation,
        .text = {0},
    };
    return xQueueSend(s_intent_q, &it, 0) == pdTRUE;
}

bool ui_model_notify(uint32_t generation)
{
    if (s_model_q == NULL) return false;
    /* 最新代际覆盖旧代际：队列满时也保留最新一份。 */
    return xQueueOverwrite(s_model_q, &generation) == pdTRUE;
}

bool intent_post_isr(intent_type_t type, int payload)
{
    if (s_intent_q == NULL) return false;
    intent_t it = { .type = type, .payload = payload, .text = {0} };
    BaseType_t hp = pdFALSE;
    BaseType_t ok = xQueueSendFromISR(s_intent_q, &it, &hp);
    if (hp == pdTRUE) portYIELD_FROM_ISR();
    return ok == pdTRUE;
}

bool intent_receive(intent_t *out, TickType_t timeout)
{
    if (s_intent_q == NULL) return false;
    return xQueueReceive(s_intent_q, out, timeout) == pdTRUE;
}

bool ui_post_evt(ui_evt_type_t type, int arg1, const char *text)
{
    return ui_post_evt2(type, arg1, 0, text);
}

bool ui_post_evt2(ui_evt_type_t type, int arg1, int arg2, const char *text)
{
    ui_evt_t e = { .type = type, .arg1 = arg1, .arg2 = arg2, .text = {0} };
    if (text) {
        size_t n = strlen(text);
        if (n >= sizeof(e.text)) {
            n = sizeof(e.text) - 1;
            while (n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80) n--;
        }
        memcpy(e.text, text, n);
        e.text[n] = '\0';
    }
    if (type == UI_EVT_EMOTION) {
        return s_emotion_q && xQueueOverwrite(s_emotion_q, &e) == pdTRUE;
    }
    return s_ui_q && xQueueSend(s_ui_q, &e, 0) == pdTRUE;
}

/* LVGL 任务上下文：所有控件操作集中在这里，外设/音频回调只到队列为止。 */
static void ui_evt_dispatch(const ui_evt_t *e)
{
    switch (e->type) {
    case UI_EVT_STATE:
        ui_hd_home_set_state((ui_state_t)e->arg1);
        break;
    case UI_EVT_MUSIC_PLAYING:
        ui_hd_home_set_music_playing(e->arg1 != 0);
        break;
    case UI_EVT_RMS:
        s_last_mic = e->arg1;
        ui_hd_home_set_levels(s_last_mic, s_last_output);
        break;
    case UI_EVT_OUTPUT_RMS:
        s_last_output = e->arg1;
        ui_hd_home_set_levels(s_last_mic, s_last_output);
        break;
    case UI_EVT_MUSIC_PCM:
        s_last_output = e->arg2;
        ui_hd_home_set_levels(s_last_mic, s_last_output);
        break;
    case UI_EVT_TOAST:
        ui_toast_show(e->text);
        break;
    case UI_EVT_ALERT_SHOW:
        ui_alert_show_reason(e->text);
        break;
    case UI_EVT_ALERT_HIDE:
        ui_alert_hide();
        break;
    case UI_EVT_CHAT_ADD_AI:
        ui_hd_home_set_subtitle(e->text);
        break;
    case UI_EVT_NAV:
        ui_hd_home_goto_card(e->arg1);
        break;
    case UI_EVT_VOLUME:
        ui_hd_home_set_volume(e->arg1);
        break;
    case UI_EVT_BRIGHTNESS:
        ui_hd_home_set_brightness(e->arg1);
        break;
    case UI_EVT_AUTO_BRIGHTNESS:
        ui_hd_home_set_auto_brightness(e->arg1 != 0);
        break;
    case UI_EVT_DEVICE_RESULT:
        if (e->arg1) {
            ui_toast_show(e->text[0] ? e->text : "已执行");
        } else {
            ui_hd_home_set_failed(e->text[0] ? e->text : "控制失败", 1200);
            ui_toast_show(e->text[0] ? e->text : "控制失败");
        }
        break;
    case UI_EVT_RIPPLE:
        ui_effects_wake_ripple();
        break;
    case UI_EVT_NET_STATE:
        ui_hd_home_set_online(e->arg1 != 0);
        if (e->arg1 && !s_ui_online) ui_effects_wake_ripple();
        s_ui_online = e->arg1 != 0;
        break;
    case UI_EVT_TIME_SYNCED:
        ui_theme_clock_set_real(e->arg1 != 0);
        break;
    case UI_EVT_AIRPLAY:
        ui_hd_home_set_airplay(e->arg1 != 0);
        break;
    case UI_EVT_MUSIC_META:
        ui_hd_home_set_music_meta(e->text);
        break;
    case UI_EVT_MUSIC_PROGRESS:
        ui_hd_home_set_music_progress(e->arg1, e->arg2);
        break;
    case UI_EVT_EMOTION:
        ui_hd_home_set_emotion(e->text);
        break;
    case UI_EVT_SUBTITLE:
        ui_hd_home_set_subtitle_ms(e->text, (uint32_t)(e->arg1 > 0 ? e->arg1 : 1300));
        break;
    case UI_EVT_VOICE_FAILED:
        ui_hd_home_set_failed(e->text[0] ? e->text : "语音失败", 1600);
        ui_toast_show(e->text[0] ? e->text : "语音失败");
        break;
    case UI_EVT_DISPLAY_OFF:
        ui_hd_home_set_display_off(e->arg1 != 0);
        ui_face_set_display_off(e->arg1 != 0);
        break;
    case UI_EVT_AUTO_ROTATE:
        ui_hd_home_set_auto_rotate(e->arg1 != 0);
        break;
    case UI_EVT_DISPLAY_ROTATION:
        ui_hd_home_set_rotation(e->arg1);
        break;
    case UI_EVT_ORIENT_CALIBRATED:
    default:
        break;
    }
}

static void ui_drain_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    int64_t now = esp_timer_get_time();
    if (s_last_drain_us != 0) {
        int64_t gap_us = now - s_last_drain_us;
        if (gap_us > s_max_gap_us) s_max_gap_us = gap_us;
        if (gap_us > 300000) {
            ESP_LOGW("ui", "LVGL stall: %lld ms (queue=%u)",
                     (long long)(gap_us / 1000), (unsigned)uxQueueMessagesWaiting(s_ui_q));
        }
    }
    s_last_drain_us = now;

    ui_evt_t e;
    while (xQueueReceive(s_ui_q, &e, 0) == pdTRUE) ui_evt_dispatch(&e);
    /* 每轮最多取一次 emotion；队列中永远只保留最新一条。 */
    if (xQueueReceive(s_emotion_q, &e, 0) == pdTRUE) ui_evt_dispatch(&e);

    /* 模型通知：只取最新代际，在 LVGL 线程内复制并应用固定快照。 */
    uint32_t gen;
    if (xQueueReceive(s_model_q, &gen, 0) == pdTRUE) {
        home_snapshot_t snap;
        home_model_copy(&snap);
        (void)gen;
        ui_hd_home_apply_snapshot(&snap);
    }

    if (s_last_report_us == 0) {
        s_last_report_us = now;
    } else if (now - s_last_report_us >= 10000000) {
        ESP_LOGI("ui", "LVGL health: stack HWM=%u words, max gap=%lld ms",
                 (unsigned)uxTaskGetStackHighWaterMark(NULL), (long long)(s_max_gap_us / 1000));
        s_max_gap_us = 0;
        s_last_report_us = now;
    }
}

void ui_intent_start_drain(void)
{
    lv_timer_create(ui_drain_timer_cb, 20, NULL);
}
