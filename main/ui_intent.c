#include "ui_intent.h"

#include <string.h>

#include "esp_log.h"

#include "home_model.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "ui_alert.h"
#include "ui_effects.h"
#include "ui_hd_home.h"
#include "ui_face.h"
#include "ui_page_device.h"
#include "ui_page_home.h"
#include "ui_page_music.h"
#include "ui_pages.h"
#include "ui_quick_panel.h"
#include "ui_screensaver.h"
#include "ui_status_arc.h"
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
static volatile int s_artwork_latest_version;

void intent_bus_init(void)
{
    if (s_intent_q == NULL) s_intent_q = xQueueCreate(16, sizeof(intent_t));
    if (s_ui_q == NULL) s_ui_q = xQueueCreate(20, sizeof(ui_evt_t));
    if (s_emotion_q == NULL) s_emotion_q = xQueueCreate(1, sizeof(ui_evt_t));
    if (s_model_q == NULL) s_model_q = xQueueCreate(1, sizeof(uint32_t));
}

void ui_artwork_version_set(int version)
{
    s_artwork_latest_version = version;
}

void ui_artwork_version_next(void)
{
    s_artwork_latest_version++;
}

bool ui_artwork_version_is_current(int version)
{
    return version == s_artwork_latest_version;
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
    if (text) strncpy(it.text, text, sizeof(it.text) - 1);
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
    if (text) strncpy(e.text, text, sizeof(e.text) - 1);
    if (type == UI_EVT_EMOTION) {
        return s_emotion_q && xQueueOverwrite(s_emotion_q, &e) == pdTRUE;
    }
    return s_ui_q && xQueueSend(s_ui_q, &e, 0) == pdTRUE;
}

static void status_levels_refresh(void)
{
    ui_status_arc_set_levels(s_last_mic, s_last_output);
}

/* LVGL 任务上下文：所有控件操作集中在这里，外设/音频回调只到队列为止。 */
static void ui_evt_dispatch(const ui_evt_t *e)
{
    switch (e->type) {
    case UI_EVT_STATE:
        ui_hd_home_set_state((ui_state_t)e->arg1);
        ui_page_home_set_state((ui_state_t)e->arg1);
        ui_page_music_set_state((ui_state_t)e->arg1);
        ui_status_arc_set_state((ui_state_t)e->arg1);
        ui_screensaver_set_state((ui_state_t)e->arg1);
        break;
    case UI_EVT_MUSIC_PLAYING:
        ui_hd_home_set_music_playing(e->arg1 != 0);
        ui_page_music_set_playing(e->arg1 != 0);
        ui_page_home_set_music(e->arg1 != 0);
        break;
    case UI_EVT_RMS:
        s_last_mic = e->arg1;
        ui_hd_home_set_levels(s_last_mic, s_last_output);
        ui_page_home_set_rms(e->arg1);
        ui_page_music_set_rms(e->arg1);
        status_levels_refresh();
        break;
    case UI_EVT_OUTPUT_RMS:
        s_last_output = e->arg1;
        ui_hd_home_set_levels(s_last_mic, s_last_output);
        ui_page_home_set_output_rms(e->arg1);
        ui_page_music_set_output_rms(e->arg1);
        status_levels_refresh();
        break;
    case UI_EVT_MUSIC_PCM:
        s_last_output = e->arg2;
        ui_hd_home_set_levels(s_last_mic, s_last_output);
        ui_page_music_set_pcm(e->arg1, e->arg2);
        ui_page_music_set_output_rms(e->arg2);
        ui_page_home_set_output_rms(e->arg2);
        status_levels_refresh();
        break;
    case UI_EVT_TOAST:
        ui_toast_show(e->text);
        break;
    case UI_EVT_ALERT_SHOW:
        ui_alert_show_reason(e->text);
        ui_page_music_sync_visibility();
        break;
    case UI_EVT_ALERT_HIDE:
        ui_alert_hide();
        ui_page_music_sync_visibility();
        break;
    case UI_EVT_CHAT_ADD_AI:
        ui_hd_home_set_subtitle(e->text);
        ui_page_home_set_subtitle(e->text);
        break;
    case UI_EVT_CHAT_ADD_ME:
        break;                         /* v3 屏幕不复读用户语音 */
    case UI_EVT_NAV:
        ui_hd_home_goto_card(e->arg1);
        ui_pages_goto(e->arg1, true);
        break;
    case UI_EVT_VOLUME:
        ui_hd_home_set_volume(e->arg1);
        ui_page_music_set_volume(e->arg1);
        ui_quick_panel_set_volume(e->arg1);
        break;
    case UI_EVT_BRIGHTNESS:
        ui_hd_home_set_brightness(e->arg1);
        ui_quick_panel_set_brightness(e->arg1);
        break;
    case UI_EVT_AUTO_BRIGHTNESS:
        ui_hd_home_set_auto_brightness(e->arg1 != 0);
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
        if (s_ui_online) ui_page_device_ack(e->arg1);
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
        ui_status_arc_set_online(e->arg1 != 0);
        ui_page_home_set_online(e->arg1 != 0);
        ui_page_device_set_online(e->arg1 != 0);
        if (e->arg1 && !s_ui_online) ui_effects_wake_ripple();
        s_ui_online = e->arg1 != 0;
        break;
    case UI_EVT_TIME_SYNCED:
        ui_theme_clock_set_real(e->arg1 != 0);
        break;
    case UI_EVT_AIRPLAY:
        ui_hd_home_set_airplay(e->arg1 != 0);
        ui_page_music_set_airplay(e->arg1 != 0);
        break;
    case UI_EVT_MUSIC_META:
        ui_hd_home_set_music_meta(e->text);
        ui_page_music_set_meta(e->text);
        break;
    case UI_EVT_MUSIC_PROGRESS:
        ui_hd_home_set_music_progress(e->arg1, e->arg2);
        ui_page_music_set_progress(e->arg1, e->arg2);
        break;
    case UI_EVT_MUSIC_ARTWORK:
        if (ui_artwork_version_is_current(e->arg2)) {
            ui_page_music_set_artwork((void *)(intptr_t)e->arg1);
        } else {
            /* 入队后又换曲：在 LVGL 线程释放整块过期封面。 */
            ui_page_music_release_artwork((void *)(intptr_t)e->arg1);
        }
        break;
    case UI_EVT_EMOTION:
        ui_hd_home_set_emotion(e->text);
        ui_page_home_set_emotion(e->text);
        break;
    case UI_EVT_SUBTITLE:
        ui_hd_home_set_subtitle(e->text);
        ui_page_home_set_subtitle(e->text);
        break;
    case UI_EVT_ACTIVITY:
        ui_screensaver_activity();
        break;
    case UI_EVT_DISPLAY_OFF:
        ui_hd_home_set_display_off(e->arg1 != 0);
        ui_face_set_display_off(e->arg1 != 0);
        ui_status_arc_set_display_off(e->arg1 != 0);
        ui_page_music_set_display_off(e->arg1 != 0);
        break;
    case UI_EVT_AUTO_ROTATE:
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
        ui_page_device_apply_snapshot(&snap);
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
