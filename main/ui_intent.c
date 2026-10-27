#include "ui_intent.h"

#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "ui_theme.h"
#include "ui_status_bar.h"
#include "ui_pages.h"
#include "ui_page_home.h"
#include "ui_page_chat.h"
#include "ui_page_music.h"
#include "ui_page_device.h"
#include "ui_page_settings.h"
#include "ui_alert.h"
#include "ui_toast.h"
#include "ui_effects.h"

static QueueHandle_t s_intent_q = NULL;  // 意图总线
static QueueHandle_t s_ui_q = NULL;      // UI 事件队列
static int64_t s_last_drain_us = 0;      // LVGL 任务上次 drain 的时间（停顿检测）
static int64_t s_last_report_us = 0;
static int64_t s_max_gap_us = 0;

void intent_bus_init(void)
{
    if (s_intent_q == NULL) {
        s_intent_q = xQueueCreate(16, sizeof(intent_t));
    }
    if (s_ui_q == NULL) {
        s_ui_q = xQueueCreate(16, sizeof(ui_evt_t));
    }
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
    intent_t it = { .type = type, .payload = payload, .payload2 = payload2, .text = {0} };
    if (text) {
        strncpy(it.text, text, sizeof(it.text) - 1);
    }
    return xQueueSend(s_intent_q, &it, 0) == pdTRUE;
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
    if (s_ui_q == NULL) return false;
    ui_evt_t e = { .type = type, .arg1 = arg1, .arg2 = arg2, .text = {0} };
    if (text) {
        strncpy(e.text, text, sizeof(e.text) - 1);
    }
    return xQueueSend(s_ui_q, &e, 0) == pdTRUE;
}

/* LVGL 任务上下文：把队列里的 UI 事件逐条派发给各界面模块 */
static void ui_evt_dispatch(const ui_evt_t *e)
{
    switch (e->type) {
    case UI_EVT_STATE:
        ui_status_bar_set_state((ui_state_t)e->arg1);
        ui_page_chat_set_state((ui_state_t)e->arg1);
        ui_page_home_set_state((ui_state_t)e->arg1);
        break;
    case UI_EVT_MUSIC_PLAYING:
        ui_page_music_set_playing(e->arg1);
        ui_status_bar_set_music_playing(e->arg1);
        ui_page_home_set_music(e->arg1 != 0);
        break;
    case UI_EVT_RMS:
        ui_page_chat_set_rms(e->arg1);
        ui_page_home_set_rms(e->arg1);
        break;
    case UI_EVT_TOAST:
        ui_toast_show(e->text);
        break;
    case UI_EVT_ALERT_SHOW:
        ui_alert_show();
        break;
    case UI_EVT_ALERT_HIDE:
        ui_alert_hide();
        break;
    case UI_EVT_CHAT_ADD_AI:
        ui_page_chat_add_bubble(e->text, true);
        break;
    case UI_EVT_CHAT_ADD_ME:
        ui_page_chat_add_bubble(e->text, false);
        break;
    case UI_EVT_NAV:
        ui_pages_goto(e->arg1, true);
        break;
    case UI_EVT_VOLUME:
        ui_status_bar_set_volume(e->arg1);
        ui_page_music_set_volume(e->arg1);
        ui_page_settings_set_volume(e->arg1);
        break;
    case UI_EVT_IDENTITY:
        ui_status_bar_set_identity(e->arg1);
        ui_page_settings_set_identity(e->arg1);
        break;
    case UI_EVT_MUSIC_NEXT:
        ui_page_music_next_track();
        break;
    case UI_EVT_MUSIC_PREV:
        ui_page_music_prev_track();
        break;
    case UI_EVT_WRAP_TEST:
        ui_pages_test_wrap(e->arg1 != 0);
        break;
    case UI_EVT_DEVICE_SPIN:
        ui_page_device_show_spin(e->arg1);
        break;
    case UI_EVT_DEVICE_ACK:
        ui_page_device_ack(e->arg1);
        break;
    case UI_EVT_RIPPLE:
        ui_effects_wake_ripple();
        break;
    case UI_EVT_NET_STATE:
        ui_status_bar_set_net(e->arg1 != 0);
        ui_page_settings_set_net(e->arg1 != 0, e->text);
        break;
    case UI_EVT_TIME_SYNCED:
        ui_theme_clock_set_real(e->arg1 != 0);
        break;
    case UI_EVT_AIRPLAY:
        ui_page_music_set_airplay(e->arg1 != 0);
        ui_status_bar_set_airplay(e->arg1 != 0);
        break;
    case UI_EVT_MUSIC_META:
        ui_page_music_set_meta(e->text);
        break;
    case UI_EVT_MUSIC_PROGRESS:
        ui_page_music_set_progress(e->arg1, e->arg2);   // 真实位置/时长校正
        break;
    case UI_EVT_MUSIC_ARTWORK:
        ui_page_music_set_artwork((void *)e->arg1);     // 已解码的 RGB565 图（LVGL 任务接管）
        break;
    case UI_EVT_AUTO_ROTATE:
        ui_page_settings_set_auto_rotate(e->arg1 != 0);
        break;
    case UI_EVT_ORIENT_CALIBRATED:
        ui_page_settings_set_orient_calibrated(e->arg1 != 0);
        break;
    default:
        break;
    }
}

static void ui_drain_timer_cb(lv_timer_t *t)
{
    (void)t;
    /* LVGL 健康监测：这个定时器在 LVGL 任务里跑，两次回调之间的间隔
     * 就是「LVGL 任务被饿住/卡住」的直接证据（滑屏卡死排查用）。 */
    int64_t now = esp_timer_get_time();
    if (s_last_drain_us != 0) {
        int64_t gap_us = now - s_last_drain_us;
        if (gap_us > s_max_gap_us) {
            s_max_gap_us = gap_us;
        }
        if (gap_us > 300000) {
            ESP_LOGW("ui", "LVGL stall: %lld ms (queue=%u)",
                     (long long)(gap_us / 1000),
                     (unsigned)uxQueueMessagesWaiting(s_ui_q));
        }
    }
    s_last_drain_us = now;

    ui_evt_t e;
    while (xQueueReceive(s_ui_q, &e, 0) == pdTRUE) {
        ui_evt_dispatch(&e);
    }

    if (s_last_report_us == 0) {
        s_last_report_us = now;
    } else if (now - s_last_report_us >= 10000000) {
        ESP_LOGI("ui", "LVGL health: stack HWM=%u words, max gap=%lld ms",
                 (unsigned)uxTaskGetStackHighWaterMark(NULL),
                 (long long)(s_max_gap_us / 1000));
        s_max_gap_us = 0;
        s_last_report_us = now;
    }
}

void ui_intent_start_drain(void)
{
    lv_timer_create(ui_drain_timer_cb, 20, NULL);  // 20ms 一轮，保证反馈 ≤300ms
}
