#include "voice_ai.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "esp_audio_dec_default.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_opus_enc.h"
#include "esp_timer.h"
#include "esp_transport.h"
#include "esp_transport_tcp.h"
#include "esp_transport_ws.h"

#include "airplay_esp32.h"
#include "audio_out.h"
#include "audio_visual.h"
#include "esp32_s3_szp.h"
#include "mijia_service.h"
#include "psram_task.h"
#include "tone_gen.h"
#include "ui_intent.h"
#include "wifi_net.h"

static const char *TAG = "voice_ai";

#ifndef CONFIG_HMI_VOICE_ENABLED
#define CONFIG_HMI_VOICE_ENABLED 0
#endif
#ifndef CONFIG_HMI_VOICE_VAD_ENABLE
#define CONFIG_HMI_VOICE_VAD_ENABLE 0
#endif

/*---------------- 协议/时间常数（《架构_语音AI链路》§4/§5/§7） ----------------*/
#define VOICE_USER_MAX          48
#define VOICE_TEXT_MAX          192
#define VOICE_URL_MAX           256

#define VOICE_WS_PORT           CONFIG_HMI_VOICE_WS_PORT
#define VOICE_WS_PATH           "/ws"

#define VOICE_WS_CONNECT_MS     5000
#define VOICE_WS_BG_CONNECT_MS  300
#define VOICE_WS_SEND_MS        1000
#define VOICE_REPLY_TIMEOUT_MS  60000
#define VOICE_TTS_DEADLINE_MS   10000
#define VOICE_TTS_MAX_BYTES     500000
#define VOICE_REPLY_DEDUP_MS    60000
#define VOICE_DISCARD_LATE_MS   60000

#define VOICE_RATE_HZ           16000
#define VOICE_FRAME_SAMPLES     960             /* 60 ms @ 16 kHz */
#define VOICE_BLOCK_FRAMES      320             /* 20 ms @ 16 kHz */
#define VOICE_RAW_CH_SAMPLES    4
#define VOICE_RAW_CHUNK_BYTES   (VOICE_BLOCK_FRAMES * VOICE_RAW_CH_SAMPLES * sizeof(int16_t))
#define VOICE_FRAME_PCM_BYTES   (VOICE_FRAME_SAMPLES * sizeof(int16_t))
#define VOICE_MIN_SAMPLES       1600            /* 100 ms */
#define VOICE_MAX_CAPTURE_MS    10000           /* 最大录音时长 10s 兜底 */
#define VOICE_NO_SPEECH_MS      3000            /* 前 3s 无人声取消本轮回 IDLE */
#define VOICE_NO_SPEECH_WARN_MS 1500            /* 前 1.5s 无人声打诊断日志 */
#define VOICE_HANGOVER_MS       800             /* 连续静音 800ms（700-900ms）判停 */
#define VOICE_MIN_SPEECH_MS     400             /* VAD 判停所需最短录音时长 */
#define VAD_FLOOR_LEARN_MS      300             /* 前 300ms 估算环境底噪 */
#define VAD_FLOOR_LEARN_BLOCKS  (VAD_FLOOR_LEARN_MS / 20)
#define VAD_SPEECH_MULT         2.5f
#define VAD_SILENCE_MULT        1.5f
#define VAD_ABS_SILENCE_MIN     150.0f          /* 绝对静音下限（低于 VAD_MIN_LEVEL 形成迟滞） */
#define VOICE_DING_WAIT_MS      320
#define VOICE_OPUS_SLOTS        4
#define VOICE_SLOT_DATA_MAX     4096
#define VOICE_OPUS_OUT_MAX      4096

#define VOICE_TTS_DECODE_MAX    16384           /* 解码 PCM 输出（PSRAM） */
#define VOICE_STAGING_FRAMES    2048            /* 立体声 staging = 8192 B（内部 RAM） */
#define VOICE_STAGING_BYTES     (VOICE_STAGING_FRAMES * 2 * sizeof(int16_t))
#define VOICE_DMA_DRAIN_MS      120

#define VOICE_CORE_UI           0
#if CONFIG_FREERTOS_UNICORE
#define VOICE_CORE_AUDIO        0
#else
#define VOICE_CORE_AUDIO        1
#endif

/*---------------- 类型 ----------------*/
typedef enum {
    VOICE_CANCEL_NONE = 0,
    VOICE_CANCEL_RESTART,     /* 新 PTT（下载/播放中 barge-in） */
    VOICE_CANCEL_NET,
    VOICE_CANCEL_MQTT,
    VOICE_CANCEL_ALERT,
    VOICE_CANCEL_FLIP,
} voice_cancel_reason_t;

typedef enum {
    VCMD_PTT = 1,
    VCMD_NET_UP,
    VCMD_NET_DOWN,
    VCMD_MQTT_UP,
    VCMD_MQTT_DOWN,
    VCMD_ALERT_BEGIN,
    VCMD_ALERT_END,
    VCMD_FLIP_DOWN,
    VCMD_FLIP_UP,
} voice_cmd_t;

typedef enum {
    PH_IDLE = 0,
    PH_PREPARE,
    PH_CAPTURE,
    PH_WAIT_REPLY,
    PH_DOWNLOAD,
    PH_PLAY,
} voice_phase_t;

typedef enum {
    CAP_MSG_DONE = 1,
} cap_msg_type_t;

typedef enum {
    CAP_END_STOPPED = 1,      /* 会话请求停止（手动 PTT 或取消） */
    CAP_END_VAD,
    CAP_END_MAX,
    CAP_END_NO_SPEECH,
    CAP_END_TOO_SHORT,
    CAP_END_READ_ERR,
    CAP_END_ZERO_ERR,
    CAP_END_ENC_ERR,
    CAP_END_QUEUE_OVERFLOW,
    CAP_END_MEM_ERR,
} cap_end_reason_t;

typedef struct {
    uint8_t type;
    uint8_t reason;
    uint32_t gen;
    uint32_t total_samples;
    uint32_t frames;
    uint32_t dtx_skipped;
    uint32_t bytes;
    uint32_t enc_avg_us;
    uint32_t enc_max_us;
    uint32_t enc_p99_us;
    uint32_t enc_count;
    uint16_t ch_peak[4];
    uint16_t ch_rms[4];
    int16_t ch_dc[4];
    uint32_t ch_clip[4];
    uint32_t avg_speech_rms;
    uint32_t noise_floor_rms;
} cap_done_t;

typedef struct {
    uint32_t gen;
} cap_start_t;

typedef struct {
    char user[VOICE_USER_MAX];
    char text[VOICE_TEXT_MAX];
    char url[VOICE_URL_MAX];
    bool url_rejected;
    int64_t recv_ms;
    uint32_t session_id;      /* 接收时绑定的本地会话代次；0=未在等回复 */
} voice_reply_t;

typedef struct {
    uint16_t len;                         /* 总长：4B BP3 + Opus payload */
    uint8_t data[4 + VOICE_SLOT_DATA_MAX];
} opus_slot_t;

typedef struct {
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits;
    size_t data_off;
    size_t data_len;
} wav_info_t;

typedef enum {
    DL_OK = 0,
    DL_CANCEL,
    DL_FAIL_NET,
    DL_FAIL_HTTP,
    DL_FAIL_BIG,
    DL_FAIL_TIMEOUT,
    DL_FAIL_MEM,
} dl_result_t;

typedef enum {
    PLAY_OK = 0,
    PLAY_CANCEL,
    PLAY_ERR_FORMAT,
    PLAY_ERR_DEVICE,
    PLAY_ERR_IO,
} play_result_t;

/*---------------- 全局状态 ----------------*/
static QueueHandle_t s_cmd_q;
static QueueHandle_t s_reply_q;
static QueueHandle_t s_cap_cmd_q;
static QueueHandle_t s_cap_msg_q;
static QueueHandle_t s_free_q;
static QueueHandle_t s_ready_q;
static opus_slot_t *s_slots;
static TaskHandle_t s_session_task;
static TaskHandle_t s_capture_task;

static volatile voice_phase_t s_phase = PH_IDLE;
static volatile int s_runtime_mic_slot = -1;
static uint32_t s_gen;
static uint32_t s_counters[8];      /* 诊断：VAD无语音/最短/队列溢出/迟到/重复/URL拒绝/超限/格式拒绝 */
enum {
    CNT_NO_SPEECH = 0,
    CNT_TOO_SHORT,
    CNT_QUEUE_OVERFLOW,
    CNT_LATE_REPLY,
    CNT_DUP_REPLY,
    CNT_URL_REJECT,
    CNT_DOWNLOAD_BIG,
    CNT_FORMAT_REJECT,
};

static volatile bool s_force_cancel;
static volatile uint8_t s_force_cancel_reason;
static volatile bool s_alert_phase;
static volatile bool s_audio_suppressed;

static volatile bool s_cap_stop;
static volatile bool s_capture_running;
static volatile uint32_t s_cap_active_gen;   /* 当前采集任务所属代次；超时/换代强制作废 */
static volatile uint32_t s_accept_gen;       /* 仅 stt_end 成功后置为当前会话代次 */
static bool s_manual_end;
static bool s_airplay_resume_wanted;
static int64_t s_airplay_resume_try_ms;
static uint32_t s_session_sent_frames;
static uint32_t s_session_sent_bytes;
static bool s_stt_end_sent;
static bool s_pending_restart;
static bool s_quarantine;
static int64_t s_quarantine_until_ms;
static int64_t s_discard_until_ms;
static int64_t s_wake_ms;
static int64_t s_capture_start_ms;
static int64_t s_stt_end_ms;
static int64_t s_reply_deadline_ms;
static int64_t s_reply_ms;
static int64_t s_download_ms;
static int64_t s_play_start_ms;

static char s_session_text[VOICE_TEXT_MAX];
static char s_session_url[VOICE_URL_MAX];
static bool s_session_has_text;
static bool s_session_has_url;
static uint8_t *s_tts_buf;
static size_t s_tts_len;

static char s_last_reply_text[VOICE_TEXT_MAX];
static char s_last_reply_url[VOICE_URL_MAX];
static int64_t s_last_reply_ms;

/* WS 连接 */
static esp_transport_handle_t s_ws;
static esp_transport_handle_t s_ws_parent;
static bool s_ws_connected;
static bool s_voice_ready;      /* 初始化全部完成前，禁止发起任何 WS 连接 */
static int s_ws_backoff_ms = 1000;
static int64_t s_ws_next_try_ms;
static int64_t s_ws_last_bg_log_ms;
static bool s_ws_had_connected;

/*---------------- 小工具 ----------------*/
static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void copy_utf8(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) return;
    dst[0] = '\0';
    if (src == NULL) return;
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void cmd_push(voice_cmd_t cmd)
{
    if (s_cmd_q == NULL) return;
    if (xQueueSend(s_cmd_q, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "语音命令队列满，丢弃 cmd=%d", (int)cmd);
    }
}

static bool cmd_pop(voice_cmd_t *out)
{
    return s_cmd_q && xQueueReceive(s_cmd_q, out, 0) == pdTRUE;
}

static void emit_state(ui_state_t st)
{
    (void)intent_post_voice(INTENT_VOICE_EVT, VOICE_UI_STATE, (int)st, s_gen, NULL);
}

static void emit_toast(const char *text)
{
    (void)intent_post_voice(INTENT_VOICE_EVT, VOICE_UI_TOAST, 0, s_gen, text);
}

static void emit_failed(const char *text)
{
    (void)intent_post_voice(INTENT_VOICE_EVT, VOICE_UI_FAILED, 0, s_gen, text);
}

static void emit_subtitle(const char *text, uint32_t hold_ms)
{
    if (text == NULL || text[0] == '\0') return;
    (void)intent_post_voice(INTENT_VOICE_EVT, VOICE_UI_SUBTITLE, (int)hold_ms,
                            s_gen, text);
}

static void emit_ripple(void)
{
    (void)intent_post_voice(INTENT_VOICE_EVT, VOICE_UI_RIPPLE, 0, s_gen, NULL);
}

static void set_force_cancel(voice_cancel_reason_t reason)
{
    s_force_cancel_reason = (uint8_t)reason;
    s_force_cancel = true;
}

static void clear_force_cancel_if(voice_cancel_reason_t reason)
{
    if (s_force_cancel && s_force_cancel_reason == (uint8_t)reason) {
        s_force_cancel = false;
        s_force_cancel_reason = 0;
    }
}

static uint8_t pop_force_cancel(void)
{
    if (!s_force_cancel) return VOICE_CANCEL_NONE;
    uint8_t r = s_force_cancel_reason;
    s_force_cancel = false;
    s_force_cancel_reason = 0;
    return r;
}

/*---------------- URL 白名单 ----------------*/
bool voice_ai_tts_url_valid(const char *url)
{
    static const char prefix[] = "http://";
    static const char path_prefix[] = "/tts/";
    const char *host = CONFIG_HMI_CHOBIST_HOST;
    if (url == NULL || url[0] == '\0' || host == NULL || host[0] == '\0') {
        return false;
    }
    size_t len = strlen(url);
    if (len >= VOICE_URL_MAX) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)url[i];
        if (c < 0x20 || c == 0x7f || c == ' ') return false;
    }
    if (strncmp(url, prefix, sizeof(prefix) - 1) != 0) return false;
    const char *p = url + sizeof(prefix) - 1;
    const char *host_start = p;
    while (*p && *p != ':' && *p != '/') p++;
    size_t host_len = (size_t)(p - host_start);
    if (host_len == 0 || host_len != strlen(host)) return false;
    if (strncasecmp(host_start, host, host_len) != 0) return false;
    if (*p != ':') return false;
    p++;
    if (!isdigit((unsigned char)*p)) return false;
    char *endp = NULL;
    long port = strtol(p, &endp, 10);
    if (endp == p || port != CONFIG_HMI_HTTP_PORT) return false;
    p = endp;
    if (*p != '/') return false;
    if (strncmp(p, path_prefix, sizeof(path_prefix) - 1) != 0) return false;
    if (strstr(p, "..") != NULL) return false;
    return p[sizeof(path_prefix) - 1] != '\0';
}

/*---------------- MQTT reply 入口 ----------------*/
void voice_ai_on_reply(const char *user, const char *text, const char *tts_url)
{
    if (s_reply_q == NULL) {
        ESP_LOGW(TAG, "reply 入口未就绪（voice_ai_start 未成功），丢弃");
        return;
    }
    voice_reply_t r;
    memset(&r, 0, sizeof(r));
    copy_utf8(r.user, sizeof(r.user), user);
    copy_utf8(r.text, sizeof(r.text), text);
    if (tts_url && tts_url[0]) {
        if (voice_ai_tts_url_valid(tts_url)) {
            copy_utf8(r.url, sizeof(r.url), tts_url);
        } else {
            r.url_rejected = true;
            s_counters[CNT_URL_REJECT]++;
            ESP_LOGW(TAG, "TTS URL 校验拒绝（非配置 host/port/tts 路径），按文本降级");
        }
    }
    if (r.text[0] == '\0' && r.url[0] == '\0') {
        ESP_LOGW(TAG, "reply 无有效 text/tts_url，丢弃");
        return;
    }
    r.recv_ms = now_ms();
    r.session_id = s_accept_gen;
    ESP_LOGI(TAG, "收到 MQTT reply：user=%s text_len=%u has_url=%d rejected=%d sid=%u",
             r.user[0] ? r.user : "(空)", (unsigned)strlen(r.text),
             r.url[0] ? 1 : 0, r.url_rejected ? 1 : 0, (unsigned)r.session_id);
    if (xQueueSend(s_reply_q, &r, 0) != pdTRUE) {
        ESP_LOGW(TAG, "reply 队列满，丢弃");
    }
}

/*---------------- WS 连接管理 ----------------*/
/* 配置来源只有 Kconfig：CONFIG_HMI_CHOBIST_HOST / CONFIG_HMI_VOICE_WS_PORT。
 * 任一缺失、为空、端口非法或初始化未完成时一律不发起连接，避免把 NULL/空
 * host 或未初始化的传输句柄交给 esp_transport_connect。 */
static bool ws_config_valid(void)
{
#if !CONFIG_HMI_VOICE_ENABLED
    return false;
#else
    const char *host = CONFIG_HMI_CHOBIST_HOST;
    const int port = VOICE_WS_PORT;
    if (host == NULL || host[0] == '\0') {
        return false;
    }
    if (port <= 0 || port > 65535) {
        return false;
    }
    return true;
#endif
}

static void ws_close_handle(void)
{
    if (s_ws) {
        esp_transport_close(s_ws);
        esp_transport_destroy(s_ws);
        s_ws = NULL;
    }
    if (s_ws_parent) {
        esp_transport_destroy(s_ws_parent);
        s_ws_parent = NULL;
    }
    s_ws_connected = false;
}

static bool ws_send_hello(void)
{
    if (!s_ws || !s_ws_connected) return false;
    static const char hello[] =
        "{\"type\":\"hello\",\"version\":3,\"transport\":\"websocket\","
        "\"audio_params\":{\"format\":\"opus\",\"sample_rate\":16000,"
        "\"channels\":1,\"frame_duration\":60}}";
    char tmp[sizeof(hello)];
    memcpy(tmp, hello, sizeof(hello));
    int n = esp_transport_ws_send_raw(
        s_ws, (ws_transport_opcodes_t)(WS_TRANSPORT_OPCODES_TEXT | WS_TRANSPORT_OPCODES_FIN),
        tmp, (int)strlen(hello), VOICE_WS_SEND_MS);
    if (n != (int)strlen(hello)) {
        ESP_LOGW(TAG, "WS hello 发送失败：ret=%d", n);
        return false;
    }
    return true;
}

static bool ws_open_and_hello(int timeout_ms)
{
    if (!s_voice_ready || !ws_config_valid()) {
        return false;
    }
    const char *host = CONFIG_HMI_CHOBIST_HOST;
    if (host == NULL || host[0] == '\0') {
        return false;
    }
    if (timeout_ms <= 0) {
        timeout_ms = 1;
    }
    ws_close_handle();
    /* butler :8888 是明文 WebSocket 服务，父传输必须是 plain TCP：
     * esp_transport_tcp_init() 设置 cfg.is_plain_tcp=true，最终走
     * esp_tls_plain_tcp_connect()，不做 TLS 握手。禁止改成
     * esp_transport_ssl_init()/TLS，否则会把明文 WS 当 wss 连接。 */
    s_ws_parent = esp_transport_tcp_init();
    if (s_ws_parent == NULL) return false;
    s_ws = esp_transport_ws_init(s_ws_parent);
    if (s_ws == NULL) {
        esp_transport_destroy(s_ws_parent);
        s_ws_parent = NULL;
        return false;
    }
    esp_transport_ws_set_path(s_ws, VOICE_WS_PATH);
    esp_transport_ws_set_user_agent(s_ws, "xiaoan-esp32s3");
    int ret = esp_transport_connect(s_ws, host, VOICE_WS_PORT,
                                    timeout_ms);
    if (ret < 0) {
        ESP_LOGW(TAG, "WS 连接 %s:%d%s 失败（ret=%d, timeout=%dms）", host,
                 VOICE_WS_PORT, VOICE_WS_PATH, ret, timeout_ms);
        ws_close_handle();
        return false;
    }
    s_ws_connected = true;
    if (!ws_send_hello()) {
        ws_close_handle();
        return false;
    }
    s_ws_backoff_ms = 1000;
    s_ws_next_try_ms = 0;
    s_ws_had_connected = true;
    ESP_LOGI(TAG, "WS 已连接 %s:%d/ws 并发送 hello（不等待不存在的 ack）",
             host, VOICE_WS_PORT);
    return true;
}

/* 会话按需连接：已连则补发 hello 探活；失败重连一次，总预算 5s。 */
static bool ws_ensure_for_session(void)
{
    if (s_ws && s_ws_connected) {
        if (ws_send_hello()) {
            ESP_LOGI(TAG, "会话复用已有 WS 连接 %s:%d%s 并补发 hello",
                     CONFIG_HMI_CHOBIST_HOST, VOICE_WS_PORT, VOICE_WS_PATH);
            return true;
        }
        ESP_LOGW(TAG, "WS 空闲连接已失效，重建连接");
        ws_close_handle();
    }
    int64_t deadline = now_ms() + VOICE_WS_CONNECT_MS;
    ESP_LOGI(TAG, "会话建立 WS 连接 %s:%d%s（预算 %d ms）",
             CONFIG_HMI_CHOBIST_HOST, VOICE_WS_PORT, VOICE_WS_PATH,
             VOICE_WS_CONNECT_MS);
    for (int attempt = 0; attempt < 2; attempt++) {
        int64_t remain = deadline - now_ms();
        if (remain <= 0) break;
        int timeout = remain > VOICE_WS_CONNECT_MS ? VOICE_WS_CONNECT_MS : (int)remain;
        if (ws_open_and_hello(timeout)) return true;
        if (attempt == 0 && remain > 400) {
            vTaskDelay(pdMS_TO_TICKS(150));
        }
    }
    return false;
}

static bool ws_send_text(const char *json)
{
    if (!s_ws || !s_ws_connected || json == NULL) return false;
    size_t len = strlen(json);
    if (len >= 64) return false;
    char tmp[64];
    memcpy(tmp, json, len + 1);
    int n = esp_transport_ws_send_raw(
        s_ws, (ws_transport_opcodes_t)(WS_TRANSPORT_OPCODES_TEXT | WS_TRANSPORT_OPCODES_FIN),
        tmp, (int)len, VOICE_WS_SEND_MS);
    if (n != (int)len) {
        ESP_LOGW(TAG, "WS 文本发送失败：ret=%d len=%u", n, (unsigned)len);
        ws_close_handle();
        return false;
    }
    return true;
}

static bool ws_send_binary_slot(uint8_t idx)
{
    if (!s_slots || idx >= VOICE_OPUS_SLOTS) return false;
    if (!s_ws || !s_ws_connected) return false;
    opus_slot_t *slot = &s_slots[idx];
    /* 显式 BINARY|FIN 帧：与 butler 的 WS read(Binary) + BP3 解析对齐。 */
    int n = esp_transport_ws_send_raw(
        s_ws,
        (ws_transport_opcodes_t)(WS_TRANSPORT_OPCODES_BINARY | WS_TRANSPORT_OPCODES_FIN),
        (const char *)slot->data, slot->len, VOICE_WS_SEND_MS);
    if (n != slot->len) {
        ESP_LOGW(TAG, "WS 音频帧发送失败：ret=%d len=%u connected=%d",
                 n, (unsigned)slot->len, s_ws_connected ? 1 : 0);
        ws_close_handle();
        return false;
    }
    return true;
}

/* 空闲后台退避重连：只在 IDLE，不恢复旧会话、不重放旧音频。 */
static void ws_idle_reconnect_step(void)
{
    if (!s_voice_ready || !ws_config_valid()) return;
    if (!wifi_net_is_connected()) return;
    if (s_ws_connected) return;
    int64_t now = now_ms();
    if (now < s_ws_next_try_ms) return;
    if (ws_open_and_hello(VOICE_WS_BG_CONNECT_MS)) {
        ESP_LOGI(TAG, "WS 后台重连成功");
        s_ws_last_bg_log_ms = now;
        s_ws_backoff_ms = 1000;
        return;
    }
    s_ws_next_try_ms = now + s_ws_backoff_ms;
    if (now - s_ws_last_bg_log_ms >= 30000) {
        s_ws_last_bg_log_ms = now;
        ESP_LOGW(TAG, "WS 后台重连失败，%d ms 后重试（封顶 30s）", s_ws_backoff_ms);
    }
    s_ws_backoff_ms *= 2;
    if (s_ws_backoff_ms > 30000) s_ws_backoff_ms = 30000;
}

/*---------------- 采集队列 ----------------*/
static void queues_reset(void)
{
    if (s_ready_q) xQueueReset(s_ready_q);
    if (s_free_q) xQueueReset(s_free_q);
    if (s_free_q) {
        for (uint8_t i = 0; i < VOICE_OPUS_SLOTS; i++) {
            xQueueSend(s_free_q, &i, 0);
        }
    }
}

static void drain_cap_msg_q(void)
{
    if (!s_cap_msg_q) return;
    cap_done_t m;
    while (xQueueReceive(s_cap_msg_q, &m, 0) == pdTRUE) { }
}

/*---------------- Opus 编码辅助 ----------------*/
typedef struct {
    void *enc;
    int in_size;
    int out_size;
    uint8_t *out_buf;
    int16_t *mono_buf;
    uint32_t *frames;
    uint32_t *dtx_skipped;
    uint64_t *bytes;
    uint64_t *enc_sum_us;
    uint32_t *enc_max_us;
    uint32_t *enc_count;
    int *end_reason;
} cap_enc_ctx_t;

static bool capture_encode_frame(cap_enc_ctx_t *ctx, const int16_t *pcm960)
{
    if (ctx->end_reason && *ctx->end_reason != 0) return false;
    int64_t t0 = esp_timer_get_time();
    esp_audio_enc_in_frame_t in_frame = {
        .buffer = (uint8_t *)pcm960,
        .len = (uint32_t)ctx->in_size,
    };
    esp_audio_enc_out_frame_t out_frame = {
        .buffer = ctx->out_buf,
        .len = (uint32_t)ctx->out_size,
        .encoded_bytes = 0,
    };
    esp_audio_err_t er = esp_opus_enc_process(ctx->enc, &in_frame, &out_frame);
    int64_t dt = esp_timer_get_time() - t0;
    if (er != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "Opus 编码失败：%d", (int)er);
        if (ctx->end_reason) *ctx->end_reason = CAP_END_ENC_ERR;
        return false;
    }
    if (ctx->enc_count) {
        (*ctx->enc_count)++;
    }
    if (ctx->enc_sum_us) *ctx->enc_sum_us += (uint64_t)dt;
    if (ctx->enc_max_us && (uint32_t)dt > *ctx->enc_max_us) *ctx->enc_max_us = (uint32_t)dt;
    if (out_frame.encoded_bytes == 0) {
        if (ctx->dtx_skipped) (*ctx->dtx_skipped)++;
        return true;   /* DTX 空载荷不发空 BP3 音频帧 */
    }
    if (out_frame.encoded_bytes > VOICE_SLOT_DATA_MAX ||
        out_frame.encoded_bytes > 65535) {
        ESP_LOGE(TAG, "Opus 帧超出槽位上限：%u B", (unsigned)out_frame.encoded_bytes);
        if (ctx->end_reason) *ctx->end_reason = CAP_END_ENC_ERR;
        return false;
    }
    uint8_t idx;
    if (xQueueReceive(s_free_q, &idx, 0) != pdTRUE) {
        if (ctx->end_reason) *ctx->end_reason = CAP_END_QUEUE_OVERFLOW;
        return false;
    }
    opus_slot_t *slot = &s_slots[idx];
    uint16_t payload = (uint16_t)out_frame.encoded_bytes;
    slot->len = (uint16_t)(4 + payload);
    slot->data[0] = 0x00;
    slot->data[1] = 0x00;
    slot->data[2] = (uint8_t)(payload >> 8);
    slot->data[3] = (uint8_t)(payload & 0xFF);
    memcpy(slot->data + 4, ctx->out_buf, payload);
    if (xQueueSend(s_ready_q, &idx, 0) != pdTRUE) {
        uint8_t back = idx;
        xQueueSend(s_free_q, &back, 0);
        if (ctx->end_reason) *ctx->end_reason = CAP_END_QUEUE_OVERFLOW;
        return false;
    }
    if (ctx->frames) (*ctx->frames)++;
    if (ctx->bytes) *ctx->bytes += payload;
    return true;
}

static void sort_u32(uint32_t *a, int n)
{
    for (int i = 1; i < n; i++) {
        uint32_t v = a[i];
        int j = i - 1;
        while (j >= 0 && a[j] > v) {
            a[j + 1] = a[j];
            j--;
        }
        a[j + 1] = v;
    }
}

static void sort_f32(float *a, int n)
{
    for (int i = 1; i < n; i++) {
        float v = a[i];
        int j = i - 1;
        while (j >= 0 && a[j] > v) {
            a[j + 1] = a[j];
            j--;
        }
        a[j + 1] = v;
    }
}

static const char *cap_end_reason_str(uint8_t reason, bool manual)
{
    switch (reason) {
    case CAP_END_VAD: return "VAD静音结束";
    case CAP_END_MAX: return "最大时长";
    case CAP_END_STOPPED: return manual ? "手动结束" : "外部停止";
    case CAP_END_NO_SPEECH: return "超时无人声";
    case CAP_END_TOO_SHORT: return "录音过短";
    default: return "异常结束";
    }
}

static void capture_run_one(uint32_t gen, int16_t *raw, int16_t *mono,
                            uint8_t *opus_out)
{
    cap_done_t done;
    memset(&done, 0, sizeof(done));
    done.type = CAP_MSG_DONE;
    done.gen = gen;
    done.reason = CAP_END_ENC_ERR;

    void *enc = NULL;
    esp_opus_enc_config_t ocfg = ESP_OPUS_ENC_CONFIG_DEFAULT();
    ocfg.sample_rate = VOICE_RATE_HZ;
    ocfg.channel = ESP_AUDIO_MONO;
    ocfg.bits_per_sample = 16;
    ocfg.bitrate = ESP_OPUS_BITRATE_AUTO;
    ocfg.frame_duration = ESP_OPUS_ENC_FRAME_DURATION_60_MS;
    ocfg.application_mode = ESP_OPUS_ENC_APPLICATION_VOIP;
    ocfg.complexity = 3;
    ocfg.enable_fec = false;
    ocfg.enable_dtx = true;
    ocfg.enable_vbr = true;
    esp_audio_err_t er = esp_opus_enc_open(&ocfg, sizeof(ocfg), &enc);
    if (er != ESP_AUDIO_ERR_OK || enc == NULL) {
        ESP_LOGE(TAG, "Opus encoder 打开失败：%d", (int)er);
        done.reason = CAP_END_ENC_ERR;
        goto post;
    }
    int in_size = 0, out_size = 0;
    if (esp_opus_enc_get_frame_size(enc, &in_size, &out_size) != ESP_AUDIO_ERR_OK ||
        in_size != VOICE_FRAME_PCM_BYTES || out_size <= 0 ||
        out_size > VOICE_OPUS_OUT_MAX) {
        ESP_LOGE(TAG, "Opus 帧参数异常：in=%d out=%d（上限 %d）", in_size,
                 out_size, VOICE_OPUS_OUT_MAX);
        done.reason = CAP_END_ENC_ERR;
        goto close_enc;
    }

    cap_enc_ctx_t ctx = {
        .enc = enc,
        .in_size = in_size,
        .out_size = out_size,
        .out_buf = opus_out,
        .mono_buf = mono,
        .frames = &done.frames,
        .dtx_skipped = &done.dtx_skipped,
        .bytes = NULL,
        .enc_sum_us = NULL,
        .enc_max_us = &done.enc_max_us,
        .enc_count = &done.enc_count,
        .end_reason = NULL,
    };
    uint64_t bytes_total = 0;
    uint64_t enc_sum_us = 0;
    uint32_t enc_times[64];
    int enc_time_n = 0;
    int end_reason = 0;
    ctx.bytes = &bytes_total;
    ctx.enc_sum_us = &enc_sum_us;
    ctx.end_reason = &end_reason;

    int slot = voice_ai_mic_slot_get();
    const bool auto_slot = (CONFIG_HMI_VOICE_MIC_SLOT < 0);
    int fill = 0;
    int read_err_streak = 0;
    int zero_streak = 0;
    int block_idx = 0;
    uint32_t total_samples = 0;
    uint32_t samples_per_ch = 0;
    int64_t ch_sum[4] = {0, 0, 0, 0};
    uint64_t ch_sq[4] = {0, 0, 0, 0};
    uint32_t ch_peak[4] = {0, 0, 0, 0};
    uint32_t ch_clip[4] = {0, 0, 0, 0};

    float learn_rms[VAD_FLOOR_LEARN_BLOCKS];
    float noise_floor = 0.0f;
    int noise_blocks = 0;
    bool floor_ready = false;
    float speech_thresh = (float)CONFIG_HMI_VOICE_VAD_MIN_LEVEL;
    float silence_thresh = VAD_ABS_SILENCE_MIN;
    bool speech_started = false;
    int speech_votes = 0;
    double speech_rms_sum = 0.0;
    uint32_t speech_rms_blocks = 0;
    int64_t last_speech_ms = now_ms();
    int64_t cap_start_ms = now_ms();
    int64_t last_vad_log_ms = cap_start_ms;
    bool no_speech_warn_logged = false;
    bool stack_hwm_1s_logged = false;

    if (auto_slot) {
        uint64_t psq[4] = {0, 0, 0, 0};
        int got = 0;
        for (int b = 0; b < 10; b++) {
            if (bsp_get_feed_data(true, raw, VOICE_RAW_CHUNK_BYTES) != ESP_OK) break;
            for (int ch = 0; ch < 4; ch++) {
                uint64_t sq = 0;
                for (int i = 0; i < VOICE_BLOCK_FRAMES; i++) {
                    int32_t v = raw[i * 4 + ch];
                    sq += (uint64_t)((int64_t)v * (int64_t)v);
                }
                psq[ch] += sq;
            }
            got++;
        }
        if (got > 0) {
            int best = 0;
            for (int ch = 1; ch < 4; ch++) {
                if (psq[ch] > psq[best]) best = ch;
            }
            slot = best;
            s_runtime_mic_slot = best;
            double n = (double)got * VOICE_BLOCK_FRAMES;
            ESP_LOGI(TAG, "自动选麦 slot=%d 预探测RMS=[%.0f,%.0f,%.0f,%.0f]",
                     slot, sqrt((double)psq[0] / n), sqrt((double)psq[1] / n),
                     sqrt((double)psq[2] / n), sqrt((double)psq[3] / n));
        }
    }

    while (end_reason == 0) {
        if (s_cap_stop || gen != s_cap_active_gen) {
            end_reason = CAP_END_STOPPED;
            break;
        }
        esp_err_t rerr = bsp_get_feed_data(true, raw, VOICE_RAW_CHUNK_BYTES);
        if (rerr != ESP_OK) {
            if (++read_err_streak >= 3) {
                ESP_LOGW(TAG, "I2S 读取连续失败：%s", esp_err_to_name(rerr));
                end_reason = CAP_END_READ_ERR;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        read_err_streak = 0;

        /* 1) 四通道审计统计 + 选中通道去直流/限幅。 */
        bool sel_raw_nonzero = false;
        for (int ch = 0; ch < 4; ch++) {
            int64_t s = 0;
            uint64_t sq = 0;
            for (int i = 0; i < VOICE_BLOCK_FRAMES; i++) {
                int16_t v = raw[i * 4 + ch];
                int32_t av = v < 0 ? -(int32_t)v : (int32_t)v;
                if ((uint32_t)av > ch_peak[ch]) ch_peak[ch] = (uint32_t)av;
                if (av >= 32760) ch_clip[ch]++;
                s += v;
                sq += (int64_t)v * (int64_t)v;
                if (ch == slot && v != 0) sel_raw_nonzero = true;
            }
            ch_sum[ch] += s;
            ch_sq[ch] += sq;
        }
        samples_per_ch += VOICE_BLOCK_FRAMES;
        int32_t mean = (int32_t)(ch_sum[slot] / (int64_t)samples_per_ch);

        int16_t prev = 0;
        int zc = 0;
        uint64_t sel_sq = 0;
        for (int i = 0; i < VOICE_BLOCK_FRAMES; i++) {
            int32_t v = (int32_t)raw[i * 4 + slot] - mean;
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            int16_t sv = (int16_t)v;
            if (i > 0 && ((sv >= 0) != (prev >= 0))) zc++;
            prev = sv;
            mono[fill++] = sv;
            sel_sq += (int64_t)sv * (int64_t)sv;
        }
        total_samples += VOICE_BLOCK_FRAMES;
        if (!sel_raw_nonzero) {
            if (++zero_streak >= 25) {
                ESP_LOGW(TAG, "选中通道连续全零，判定麦克风不可用");
                end_reason = CAP_END_ZERO_ERR;
                break;
            }
        } else {
            zero_streak = 0;
        }

        float rms = sqrtf((float)sel_sq / (float)VOICE_BLOCK_FRAMES);
        (void)zc;
        if (!floor_ready) {
            learn_rms[noise_blocks++] = rms;
            if (noise_blocks >= VAD_FLOOR_LEARN_BLOCKS) {
                float tmp[VAD_FLOOR_LEARN_BLOCKS];
                memcpy(tmp, learn_rms, sizeof(tmp));
                sort_f32(tmp, VAD_FLOOR_LEARN_BLOCKS);
                /* 取 10 分位并约束不偏离最低块 1.3 倍，兼容起录即说话的场景 */
                float p10 = tmp[(VAD_FLOOR_LEARN_BLOCKS * 10) / 100];
                noise_floor = p10 < tmp[0] * 1.3f ? p10 : tmp[0] * 1.3f;
                if (noise_floor < 40.0f) noise_floor = 40.0f;
                floor_ready = true;
                speech_thresh = noise_floor * VAD_SPEECH_MULT;
                if (speech_thresh < (float)CONFIG_HMI_VOICE_VAD_MIN_LEVEL) {
                    speech_thresh = (float)CONFIG_HMI_VOICE_VAD_MIN_LEVEL;
                }
                silence_thresh = noise_floor * VAD_SILENCE_MULT;
                if (silence_thresh < VAD_ABS_SILENCE_MIN) silence_thresh = VAD_ABS_SILENCE_MIN;
                if (silence_thresh >= speech_thresh) silence_thresh = speech_thresh * 0.6f;
                ESP_LOGI(TAG, "VAD 底噪学习完成 slot=%d floor=%.0f speech_th=%.0f silence_th=%.0f",
                         slot, (double)noise_floor, (double)speech_thresh, (double)silence_thresh);
            }
        }
        if (CONFIG_HMI_VOICE_VAD_ENABLE && floor_ready) {
            if (rms >= speech_thresh) {
                if (++speech_votes >= 2) {
                    speech_started = true;
                }
            } else if (rms < silence_thresh) {
                speech_votes = 0;
            }
            if (speech_started && rms >= silence_thresh) {
                last_speech_ms = now_ms();
                speech_rms_sum += rms;
                speech_rms_blocks++;
            } else if (speech_votes > 0 && rms >= speech_thresh) {
                last_speech_ms = now_ms();
                speech_rms_sum += rms;
                speech_rms_blocks++;
            } else if (!speech_started && rms < silence_thresh) {
                noise_floor = noise_floor * 0.98f + rms * 0.02f;
                if (noise_floor < 40.0f) noise_floor = 40.0f;
                speech_thresh = noise_floor * VAD_SPEECH_MULT;
                if (speech_thresh < (float)CONFIG_HMI_VOICE_VAD_MIN_LEVEL) {
                    speech_thresh = (float)CONFIG_HMI_VOICE_VAD_MIN_LEVEL;
                }
                silence_thresh = noise_floor * VAD_SILENCE_MULT;
                if (silence_thresh < VAD_ABS_SILENCE_MIN) silence_thresh = VAD_ABS_SILENCE_MIN;
                if (silence_thresh >= speech_thresh) silence_thresh = speech_thresh * 0.6f;
            }
        } else if (!CONFIG_HMI_VOICE_VAD_ENABLE) {
            last_speech_ms = now_ms();
        }
        if ((block_idx & 1) == 0) {
            int level = (int)(rms * 100.0f / 3000.0f);
            if (level < 0) level = 0;
            if (level > 100) level = 100;
            ui_post_evt(UI_EVT_RMS, level, NULL);
        }
        block_idx++;

        /* 2) 60ms 组帧并 Opus/BP3 编码。 */
        if (fill >= VOICE_FRAME_SAMPLES) {
            int64_t t0 = esp_timer_get_time();
            cap_enc_ctx_t frame_ctx = ctx;
            bool ok = capture_encode_frame(&frame_ctx, mono);
            int enc_us = (int)(esp_timer_get_time() - t0);
            (void)enc_us;
            if (!ok) {
                end_reason = frame_ctx.end_reason ? *frame_ctx.end_reason : CAP_END_ENC_ERR;
                break;
            }
            if (enc_time_n < 64) {
                enc_times[enc_time_n++] = (uint32_t)enc_us;
            } else {
                /* 环形覆盖最近 64 帧用于 p99 估计 */
                static uint32_t ring_pos;
                enc_times[(ring_pos++) & 63] = (uint32_t)enc_us;
            }
            fill = 0;
        }

        /* 3) 端点检测：3s 无人声取消 / 10s 上限 / 800ms 静音 hangover（VAD 可关）。 */
        int64_t now = now_ms();
        if (now - last_vad_log_ms >= 500) {
            last_vad_log_ms = now;
            ESP_LOGI(TAG, "[VAD] t=%lldms rms=%.0f floor=%.0f sp_th=%.0f sil_th=%.0f started=%d silent_ms=%lld",
                     (long long)(now - cap_start_ms), (double)rms, (double)noise_floor,
                     (double)speech_thresh, (double)silence_thresh,
                     (int)speech_started, (long long)(now - last_speech_ms));
        }
        if (!no_speech_warn_logged && !speech_started &&
            now - cap_start_ms >= VOICE_NO_SPEECH_WARN_MS) {
            no_speech_warn_logged = true;
            ESP_LOGW(TAG, "录音前 %dms 未检测到人声 gen=%u rms=%.0f sp_th=%.0f",
                     VOICE_NO_SPEECH_WARN_MS, (unsigned)gen, (double)rms, (double)speech_thresh);
        }
        if (!stack_hwm_1s_logged && now - cap_start_ms >= 1000) {
            stack_hwm_1s_logged = true;
            ESP_LOGI(TAG, "[stack] 录音 1s HWM：voice_cap=%u B voice_sess=%u B",
                     (unsigned)uxTaskGetStackHighWaterMark(NULL),
                     s_session_task ? (unsigned)uxTaskGetStackHighWaterMark(s_session_task) : 0u);
        }
        if (CONFIG_HMI_VOICE_VAD_ENABLE && !speech_started &&
            now - cap_start_ms >= VOICE_NO_SPEECH_MS) {
            end_reason = CAP_END_NO_SPEECH;
            break;
        }
        if (now - cap_start_ms >= VOICE_MAX_CAPTURE_MS) {
            end_reason = CAP_END_MAX;
            break;
        }
        if (CONFIG_HMI_VOICE_VAD_ENABLE && speech_started &&
            now - cap_start_ms >= VOICE_MIN_SPEECH_MS &&
            now - last_speech_ms >= VOICE_HANGOVER_MS) {
            end_reason = CAP_END_VAD;
            break;
        }
    }

    /* 4) 正常结束：不足 60ms 尾块以静音补齐编码，避免丢尾音。 */
    if (end_reason == CAP_END_STOPPED || end_reason == CAP_END_VAD ||
        end_reason == CAP_END_MAX) {
        if (fill > 0) {
            memset(mono + fill, 0, (size_t)(VOICE_FRAME_SAMPLES - fill) * sizeof(int16_t));
            int64_t t0 = esp_timer_get_time();
            cap_enc_ctx_t frame_ctx = ctx;
            if (!capture_encode_frame(&frame_ctx, mono)) {
                end_reason = frame_ctx.end_reason ? *frame_ctx.end_reason : CAP_END_ENC_ERR;
            }
            int enc_us = (int)(esp_timer_get_time() - t0);
            if (enc_time_n < 64) enc_times[enc_time_n++] = (uint32_t)enc_us;
            fill = 0;
        }
    }

    if (end_reason >= CAP_END_STOPPED && end_reason <= CAP_END_MAX &&
        total_samples < VOICE_MIN_SAMPLES) {
        end_reason = CAP_END_TOO_SHORT;
    }

    done.reason = (uint8_t)end_reason;
    done.avg_speech_rms = speech_rms_blocks > 0 ? (uint32_t)(speech_rms_sum / speech_rms_blocks) : 0;
    done.noise_floor_rms = (uint32_t)noise_floor;
    done.total_samples = total_samples;
    done.bytes = (uint32_t)bytes_total;
    done.enc_avg_us = done.enc_count ? (uint32_t)(enc_sum_us / done.enc_count) : 0;
    if (enc_time_n > 0) {
        uint32_t tmp[64];
        int n = enc_time_n;
        memcpy(tmp, enc_times, (size_t)n * sizeof(uint32_t));
        sort_u32(tmp, n);
        int pidx = (n * 99) / 100;
        if (pidx >= n) pidx = n - 1;
        done.enc_p99_us = tmp[pidx];
    }
    for (int ch = 0; ch < 4; ch++) {
        done.ch_peak[ch] = (uint16_t)(ch_peak[ch] > 65535 ? 65535 : ch_peak[ch]);
        double avg_sq = samples_per_ch ? (double)ch_sq[ch] / (double)samples_per_ch : 0.0;
        double rms_d = sqrt(avg_sq);
        if (rms_d > 65535.0) rms_d = 65535.0;
        done.ch_rms[ch] = (uint16_t)rms_d;
        int64_t dc = samples_per_ch ? ch_sum[ch] / (int64_t)samples_per_ch : 0;
        if (dc > 32767) dc = 32767;
        if (dc < -32768) dc = -32768;
        done.ch_dc[ch] = (int16_t)dc;
        done.ch_clip[ch] = ch_clip[ch];
    }
    ESP_LOGI(TAG, "录音段结束 gen=%u 原因=%s(reason=%u) 起止_ms=%lld-%lld 时长=%ums "
             "平均语音RMS=%u 底噪floor=%u frames=%u bytes=%u mic_slot=%d",
             (unsigned)gen, cap_end_reason_str((uint8_t)end_reason, s_cap_stop && end_reason == CAP_END_STOPPED),
             (unsigned)end_reason, (long long)cap_start_ms, (long long)now_ms(),
             (unsigned)(total_samples * 1000 / VOICE_RATE_HZ),
             (unsigned)done.avg_speech_rms, (unsigned)done.noise_floor_rms,
             (unsigned)done.frames, (unsigned)done.bytes, slot);
    if (end_reason == CAP_END_STOPPED || end_reason == CAP_END_VAD ||
        end_reason == CAP_END_MAX) {
        ESP_LOGI(TAG, "采集统计 gen=%u reason=%u ms=%u samples=%u frames=%u dtx=%u bytes=%u "
                 "enc_avg=%uus enc_p99=%uus enc_max=%uus mic_slot=%d",
                 (unsigned)gen, (unsigned)end_reason,
                 (unsigned)(total_samples * 1000 / VOICE_RATE_HZ),
                 (unsigned)total_samples, (unsigned)done.frames,
                 (unsigned)done.dtx_skipped, (unsigned)done.bytes,
                 (unsigned)done.enc_avg_us, (unsigned)done.enc_p99_us,
                 (unsigned)done.enc_max_us, slot);
    }
    if (samples_per_ch > 0) {
        ESP_LOGI(TAG, "raw四路审计 gen=%u slot=%d 峰值=[%u,%u,%u,%u] RMS=[%u,%u,%u,%u] "
                 "DC=[%d,%d,%d,%d] clip=[%u,%u,%u,%u]",
                 (unsigned)gen, slot,
                 (unsigned)done.ch_peak[0], (unsigned)done.ch_peak[1],
                 (unsigned)done.ch_peak[2], (unsigned)done.ch_peak[3],
                 (unsigned)done.ch_rms[0], (unsigned)done.ch_rms[1],
                 (unsigned)done.ch_rms[2], (unsigned)done.ch_rms[3],
                 (int)done.ch_dc[0], (int)done.ch_dc[1],
                 (int)done.ch_dc[2], (int)done.ch_dc[3],
                 (unsigned)done.ch_clip[0], (unsigned)done.ch_clip[1],
                 (unsigned)done.ch_clip[2], (unsigned)done.ch_clip[3]);
    }

close_enc:
    if (enc) esp_opus_enc_close(enc);
post:
    if (s_cap_msg_q) {
        if (xQueueSend(s_cap_msg_q, &done, 0) != pdTRUE) {
            ESP_LOGW(TAG, "采集完成事件队列满，丢弃 gen=%u", (unsigned)gen);
        }
    }
}

static void capture_task(void *arg)
{
    (void)arg;
    int16_t *raw = heap_caps_malloc(VOICE_RAW_CHUNK_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    int16_t *mono = heap_caps_malloc(VOICE_FRAME_PCM_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    uint8_t *opus_out = heap_caps_malloc(VOICE_OPUS_OUT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (opus_out == NULL) {
        opus_out = heap_caps_malloc(VOICE_OPUS_OUT_MAX, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    ESP_LOGI(TAG, "capture_task 启动：raw=%p mono=%p opus_out=%p（core=%d prio=6）",
             raw, mono, opus_out, VOICE_CORE_AUDIO);
    ESP_LOGI(TAG, "[stack] voice_cap 启动 HWM=%u B（栈 32768 B）",
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    for (;;) {
        cap_start_t start;
        if (xQueueReceive(s_cap_cmd_q, &start, portMAX_DELAY) != pdTRUE) continue;
        if (raw == NULL || mono == NULL || opus_out == NULL) {
            cap_done_t done;
            memset(&done, 0, sizeof(done));
            done.type = CAP_MSG_DONE;
            done.gen = start.gen;
            done.reason = CAP_END_MEM_ERR;
            if (s_cap_msg_q) xQueueSend(s_cap_msg_q, &done, 0);
            continue;
        }
        capture_run_one(start.gen, raw, mono, opus_out);
    }
}

/*---------------- 下载与播放 ----------------*/
static uint8_t busy_poll_cancel(bool drain_replies)
{
    if (s_force_cancel) {
        uint8_t r = pop_force_cancel();
        return r ? r : VOICE_CANCEL_NONE;
    }
    voice_cmd_t c;
    while (cmd_pop(&c)) {
        switch (c) {
        case VCMD_PTT:
            return VOICE_CANCEL_RESTART;
        case VCMD_NET_DOWN:
            set_force_cancel(VOICE_CANCEL_NET);
            (void)pop_force_cancel();
            return VOICE_CANCEL_NET;
        case VCMD_ALERT_BEGIN:
            s_alert_phase = true;
            set_force_cancel(VOICE_CANCEL_ALERT);
            (void)pop_force_cancel();
            return VOICE_CANCEL_ALERT;
        case VCMD_FLIP_DOWN:
            s_audio_suppressed = true;
            set_force_cancel(VOICE_CANCEL_FLIP);
            (void)pop_force_cancel();
            return VOICE_CANCEL_FLIP;
        case VCMD_NET_UP:
            break;
        case VCMD_MQTT_UP:
            break;
        case VCMD_MQTT_DOWN:
            break;   /* 下载/播放不依赖 MQTT */
        case VCMD_ALERT_END:
            s_alert_phase = false;
            break;
        case VCMD_FLIP_UP:
            s_audio_suppressed = false;
            break;
        default:
            break;
        }
    }
    if (drain_replies && s_reply_q) {
        voice_reply_t r;
        while (xQueueReceive(s_reply_q, &r, 0) == pdTRUE) {
            s_counters[CNT_LATE_REPLY]++;
            ESP_LOGD(TAG, "忙碌阶段丢弃 reply（text_len=%u has_url=%d）",
                     (unsigned)strlen(r.text), r.url[0] ? 1 : 0);
        }
    }
    return VOICE_CANCEL_NONE;
}

/* 严格 WAV RIFF chunk 解析：P0 只支持 PCM16、1~2ch、实测矩阵采样率。 */
static bool wav_rate_allowed(uint32_t rate)
{
    return rate == 16000 || rate == 24000 || rate == 44100 || rate == 48000;
}

static bool wav_parse_strict(const uint8_t *buf, size_t len, wav_info_t *out)
{
    if (buf == NULL || len < 12 || out == NULL) return false;
    if (memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) return false;
    uint32_t riff_size = (uint32_t)buf[4] | ((uint32_t)buf[5] << 8) |
                         ((uint32_t)buf[6] << 16) | ((uint32_t)buf[7] << 24);
    /* riff_size 不包含前 8 字节；允许 RIFF 末尾附带额外标签字节，但不越界解析。 */
    if (riff_size < 4 || (size_t)riff_size > len - 8) return false;
    size_t riff_end = (size_t)riff_size + 8;

    bool fmt_ok = false, data_ok = false;
    wav_info_t info;
    memset(&info, 0, sizeof(info));
    size_t off = 12;
    while (off < riff_end) {
        if (riff_end - off < 8) return false;   /* 尾部残留半截 chunk 头 */
        const uint8_t *id = buf + off;
        uint32_t sz = (uint32_t)buf[off + 4] | ((uint32_t)buf[off + 5] << 8) |
                      ((uint32_t)buf[off + 6] << 16) | ((uint32_t)buf[off + 7] << 24);
        off += 8;
        if ((size_t)sz > riff_end - off) return false;   /* 越界/截断 chunk 拒绝 */
        if (memcmp(id, "fmt ", 4) == 0) {
            if (fmt_ok) return false;                    /* 重复 fmt chunk 拒绝 */
            if (sz < 16) return false;
            uint16_t fmt_tag = (uint16_t)(buf[off] | (buf[off + 1] << 8));
            uint16_t ch = (uint16_t)(buf[off + 2] | (buf[off + 3] << 8));
            uint32_t rate = (uint32_t)buf[off + 4] | ((uint32_t)buf[off + 5] << 8) |
                            ((uint32_t)buf[off + 6] << 16) | ((uint32_t)buf[off + 7] << 24);
            uint16_t block_align = (uint16_t)(buf[off + 12] | (buf[off + 13] << 8));
            uint16_t bits = (uint16_t)(buf[off + 14] | (buf[off + 15] << 8));
            if (fmt_tag != 1 || (ch != 1 && ch != 2) || bits != 16 ||
                block_align != (uint16_t)(ch * 2) || !wav_rate_allowed(rate)) {
                return false;
            }
            info.sample_rate = rate;
            info.channels = ch;
            info.bits = bits;
            fmt_ok = true;
        } else if (memcmp(id, "data", 4) == 0) {
            if (data_ok || !fmt_ok) return false;        /* 重复 data 或 data 在 fmt 前 */
            if (sz == 0) return false;
            if (sz % 2 != 0) return false;
            info.data_off = off;
            info.data_len = sz;
            data_ok = true;
        }
        off += sz;
        if ((sz & 1u) != 0) {
            if (off >= riff_end) return false;           /* RIFF 偶数对齐补齐字节缺失 */
            off++;
        }
    }
    if (off != riff_end) return false;
    if (!fmt_ok || !data_ok) return false;
    if (info.data_len % (size_t)(info.channels * 2) != 0) return false;
    if (info.data_off + info.data_len > riff_end) return false;
    *out = info;
    return true;
}

static dl_result_t tts_download(const char *url, int64_t deadline_ms,
                                voice_cancel_reason_t *cancel_reason,
                                int *http_status_out)
{
    if (cancel_reason) *cancel_reason = VOICE_CANCEL_NONE;
    if (http_status_out) *http_status_out = 0;
    if (s_tts_buf) {
        heap_caps_free(s_tts_buf);
        s_tts_buf = NULL;
        s_tts_len = 0;
    }
    uint8_t *buf = heap_caps_malloc(VOICE_TTS_MAX_BYTES,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        ESP_LOGE(TAG, "TTS 缓冲 %d B PSRAM 分配失败", VOICE_TTS_MAX_BYTES);
        return DL_FAIL_MEM;
    }
    dl_result_t result = DL_FAIL_NET;
    size_t total = 0;
    int last_status = 0;

    for (int attempt = 0; attempt < 2; attempt++) {
        if (now_ms() >= deadline_ms) {
            result = DL_FAIL_TIMEOUT;
            break;
        }
        esp_http_client_config_t cfg = {
            .url = url,
            .method = HTTP_METHOD_GET,
            .timeout_ms = 1500,
            .disable_auto_redirect = true,
            .buffer_size = 1024,
            .buffer_size_tx = 512,
        };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (client == NULL) {
            result = DL_FAIL_MEM;
            break;
        }
        esp_http_client_set_header(client, "Accept", "audio/wav, audio/x-wav, audio/mpeg, */*");
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "TTS GET open 失败（attempt %d）：%s", attempt + 1,
                     esp_err_to_name(err));
            esp_http_client_cleanup(client);
            result = DL_FAIL_NET;
            if (attempt == 0 && now_ms() + 150 < deadline_ms) {
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            break;
        }
        int64_t content_len = esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        last_status = status;
        if (http_status_out) *http_status_out = status;
        if (status >= 300 && status < 400) {
            ESP_LOGW(TAG, "TTS GET 尝试重定向 HTTP %d，禁用自动重定向，拒绝", status);
            esp_http_client_cleanup(client);
            result = DL_FAIL_HTTP;
            break;
        }
        if (status >= 500 && status < 600 && attempt == 0 && now_ms() + 200 < deadline_ms) {
            ESP_LOGW(TAG, "TTS GET HTTP %d，10s deadline 内重试一次", status);
            esp_http_client_cleanup(client);
            vTaskDelay(pdMS_TO_TICKS(150));
            total = 0;
            continue;
        }
        if (status != 200) {
            ESP_LOGW(TAG, "TTS GET HTTP %d", status);
            esp_http_client_cleanup(client);
            result = DL_FAIL_HTTP;
            break;
        }
        if (content_len > VOICE_TTS_MAX_BYTES) {
            ESP_LOGW(TAG, "TTS Content-Length %lld 超限（上限 %d）",
                     (long long)content_len, VOICE_TTS_MAX_BYTES);
            s_counters[CNT_DOWNLOAD_BIG]++;
            esp_http_client_cleanup(client);
            result = DL_FAIL_BIG;
            break;
        }
        if (content_len == 0) {
            ESP_LOGW(TAG, "TTS Content-Length 为 0");
            esp_http_client_cleanup(client);
            result = DL_FAIL_HTTP;
            break;
        }

        total = 0;
        bool attempt_failed = false;
        bool done = false;
        int64_t last_dl_log_ms = now_ms();
        size_t last_dl_log_bytes = 0;
        ESP_LOGI(TAG, "TTS HTTP GET 开始：url=%s content_len=%lld status=%d",
                 url, (long long)content_len, status);
        while (!done) {
            voice_cancel_reason_t cr = (voice_cancel_reason_t)busy_poll_cancel(true);
            if (cr != VOICE_CANCEL_NONE) {
                if (cancel_reason) *cancel_reason = cr;
                result = DL_CANCEL;
                attempt_failed = true;
                done = true;
                break;
            }
            if (now_ms() >= deadline_ms) {
                result = DL_FAIL_TIMEOUT;
                attempt_failed = true;
                done = true;
                break;
            }
            if (total >= VOICE_TTS_MAX_BYTES) {
                /* 恰好读满上限：再试探 1 字节判断是否超限 */
                char extra;
                int er = esp_http_client_read(client, &extra, 1);
                if (er > 0) {
                    s_counters[CNT_DOWNLOAD_BIG]++;
                    result = DL_FAIL_BIG;
                } else if (er == -ESP_ERR_HTTP_EAGAIN) {
                    result = DL_FAIL_TIMEOUT;
                } else {
                    result = DL_OK;
                }
                attempt_failed = (result != DL_OK);
                done = true;
                break;
            }
            int want = (int)(VOICE_TTS_MAX_BYTES - total);
            int r = esp_http_client_read(client, (char *)buf + total, want);
            if (r > 0) {
                total += (size_t)r;
                int64_t now = now_ms();
                if (total - last_dl_log_bytes >= 16384 ||
                    now - last_dl_log_ms >= 500) {
                    ESP_LOGI(TAG, "TTS 下载进度：%u/%lld B（%d%%）",
                             (unsigned)total, (long long)content_len,
                             content_len > 0
                                 ? (int)((int64_t)total * 100 / content_len) : -1);
                    last_dl_log_bytes = total;
                    last_dl_log_ms = now;
                }
                continue;
            }
            if (r == 0) {
                if (esp_http_client_is_complete_data_received(client) ||
                    (content_len > 0 && (int64_t)total >= content_len)) {
                    done = true;
                    result = DL_OK;
                    break;
                }
                if (content_len > 0 && (int64_t)total < content_len) {
                    result = DL_FAIL_NET;
                    attempt_failed = true;
                    done = true;
                    break;
                }
                /* 无 Content-Length 且返回 0：可能已结束 */
                done = true;
                result = total > 0 ? DL_OK : DL_FAIL_HTTP;
                break;
            }
            if (r == -ESP_ERR_HTTP_EAGAIN) {
                /* socket 读超时：deadline/cancel 已在循环顶部检查，继续等 */
                continue;
            }
            ESP_LOGW(TAG, "TTS GET 读取错误：%d（已收 %u B）", r, (unsigned)total);
            esp_http_client_cleanup(client);
            client = NULL;
            result = DL_FAIL_NET;
            if (total == 0 && attempt == 0 && now_ms() + 200 < deadline_ms) {
                vTaskDelay(pdMS_TO_TICKS(100));
                attempt_failed = true;
                break;
            }
            attempt_failed = true;
            done = true;
            break;
        }
        if (client) esp_http_client_cleanup(client);
        if (result == DL_CANCEL) break;
        if (attempt_failed) {
            if (result == DL_FAIL_NET && attempt == 0 && now_ms() + 200 < deadline_ms) {
                total = 0;
                continue;
            }
            break;
        }
        if (result == DL_OK) break;
        break;
    }

    if (result == DL_OK && total == 0) {
        result = DL_FAIL_HTTP;
    }
    if (result == DL_OK) {
        s_tts_buf = buf;
        s_tts_len = total;
        ESP_LOGI(TAG, "TTS 下载完成：%u B（HTTP %d）", (unsigned)total, last_status);
        return DL_OK;
    }
    heap_caps_free(buf);
    return result;
}

/* 把解码 PCM16 转/复制为 I2S 立体声槽位并写入 audio_out VOICE。 */
static play_result_t voice_write_pcm(int16_t *staging, const uint8_t *pcm_bytes,
                                     size_t bytes, uint8_t src_ch,
                                     voice_cancel_reason_t *cancel_reason)
{
    size_t frame_bytes = 2u * src_ch;
    if (bytes % frame_bytes != 0) return PLAY_ERR_FORMAT;
    size_t frames = bytes / frame_bytes;
    const int16_t *src = (const int16_t *)pcm_bytes;
    while (frames > 0) {
        voice_cancel_reason_t cr = (voice_cancel_reason_t)busy_poll_cancel(true);
        if (cr != VOICE_CANCEL_NONE) {
            if (cancel_reason) *cancel_reason = cr;
            return PLAY_CANCEL;
        }
        size_t n = frames > VOICE_STAGING_FRAMES ? VOICE_STAGING_FRAMES : frames;
        int16_t *dst = staging;
        if (src_ch == 1) {
            for (size_t i = 0; i < n; i++) {
                dst[2 * i] = src[i];
                dst[2 * i + 1] = src[i];
            }
        } else {
            memcpy(dst, src, n * 4);
        }
        audio_visual_tone_feed(dst, n);
        size_t offset = 0;
        size_t out_bytes = n * 4;
        while (offset < out_bytes) {
            size_t written = 0;
            esp_err_t err = audio_out_voice_write((const uint8_t *)dst + offset,
                                                  out_bytes - offset, &written, 100);
            if (err == ESP_OK && written > 0) {
                offset += written;
                continue;
            }
            if (err == ESP_ERR_INVALID_STATE) {
                /* 告警/取消覆盖 VOICE：按取消收敛 */
                uint8_t forced = pop_force_cancel();
                if (cancel_reason) *cancel_reason = forced ? forced : VOICE_CANCEL_ALERT;
                return PLAY_CANCEL;
            }
            ESP_LOGW(TAG, "VOICE 写 I2S 失败：%s written=%u", esp_err_to_name(err),
                     (unsigned)written);
            return PLAY_ERR_IO;
        }
        src += n * src_ch;
        frames -= n;
    }
    return PLAY_OK;
}

static play_result_t voice_play_wav(const wav_info_t *winfo,
                                    voice_cancel_reason_t *cancel_reason)
{
    if (cancel_reason) *cancel_reason = VOICE_CANCEL_NONE;
    uint8_t *dec_out = heap_caps_malloc(VOICE_TTS_DECODE_MAX,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (dec_out == NULL) {
        dec_out = heap_caps_malloc(VOICE_TTS_DECODE_MAX,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    int16_t *staging = heap_caps_malloc(VOICE_STAGING_BYTES,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (staging == NULL) {
        staging = heap_caps_malloc(VOICE_STAGING_BYTES,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (dec_out == NULL || staging == NULL) {
        ESP_LOGE(TAG, "TTS 解码/播放缓冲分配失败");
        if (dec_out) heap_caps_free(dec_out);
        if (staging) heap_caps_free(staging);
        return PLAY_ERR_IO;
    }

    esp_audio_simple_dec_cfg_t dcfg = {
        .dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_WAV,
        .dec_cfg = NULL,
        .cfg_size = 0,
        .use_frame_dec = false,
    };
    esp_audio_simple_dec_handle_t dec = NULL;
    esp_audio_err_t der = esp_audio_simple_dec_open(&dcfg, &dec);
    if (der != ESP_AUDIO_ERR_OK || dec == NULL) {
        ESP_LOGE(TAG, "WAV decoder 打开失败：%d", (int)der);
        heap_caps_free(dec_out);
        heap_caps_free(staging);
        return PLAY_ERR_FORMAT;
    }
    ESP_LOGI(TAG, "WAV decoder 打开成功：准备解码 %u B -> I2S（%uHz/%uch）",
             (unsigned)s_tts_len, (unsigned)winfo->sample_rate,
             (unsigned)winfo->channels);

    play_result_t result = PLAY_ERR_FORMAT;
    size_t pos = 0;
    bool info_ready = false;
    uint32_t rate = 0;
    uint8_t bits = 0, ch = 0;
    size_t total_decoded = 0;

    while (pos < s_tts_len) {
        voice_cancel_reason_t cr = (voice_cancel_reason_t)busy_poll_cancel(true);
        if (cr != VOICE_CANCEL_NONE) {
            if (cancel_reason) *cancel_reason = cr;
            result = PLAY_CANCEL;
            goto out;
        }
        size_t chunk = s_tts_len - pos;
        if (chunk > 1024) chunk = 1024;
        bool is_last = (pos + chunk >= s_tts_len);
        uint8_t *raw_ptr = s_tts_buf + pos;
        uint32_t raw_len = (uint32_t)chunk;
        bool raw_eos = is_last;

        while (raw_len > 0) {
            cr = (voice_cancel_reason_t)busy_poll_cancel(true);
            if (cr != VOICE_CANCEL_NONE) {
                if (cancel_reason) *cancel_reason = cr;
                result = PLAY_CANCEL;
                goto out;
            }
            esp_audio_simple_dec_raw_t raw = {
                .buffer = raw_ptr,
                .len = raw_len,
                .eos = raw_eos,
                .consumed = 0,
                .frame_recover = ESP_AUDIO_SIMPLE_DEC_RECOVERY_NONE,
            };
            esp_audio_simple_dec_out_t out_frame = {
                .buffer = dec_out,
                .len = VOICE_TTS_DECODE_MAX,
                .needed_size = 0,
                .decoded_size = 0,
            };
            der = esp_audio_simple_dec_process(dec, &raw, &out_frame);
            if (der == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                if (out_frame.needed_size > VOICE_TTS_DECODE_MAX) {
                    ESP_LOGW(TAG, "解码帧超 16KiB 预算：%u B", (unsigned)out_frame.needed_size);
                    result = PLAY_ERR_FORMAT;
                    goto out;
                }
                esp_audio_simple_dec_out_t retry_frame = {
                    .buffer = dec_out,
                    .len = out_frame.needed_size ? out_frame.needed_size : VOICE_TTS_DECODE_MAX,
                    .needed_size = 0,
                    .decoded_size = 0,
                };
                der = esp_audio_simple_dec_process(dec, &raw, &retry_frame);
                out_frame = retry_frame;
            }
            if (der != ESP_AUDIO_ERR_OK) {
                ESP_LOGE(TAG, "WAV 解码失败：%d", (int)der);
                result = PLAY_ERR_FORMAT;
                goto out;
            }
            if (out_frame.decoded_size > 0) {
                if (!info_ready) {
                    esp_audio_simple_dec_info_t info;
                    memset(&info, 0, sizeof(info));
                    if (esp_audio_simple_dec_get_info(dec, &info) != ESP_AUDIO_ERR_OK) {
                        result = PLAY_ERR_FORMAT;
                        goto out;
                    }
                    if (info.bits_per_sample != 16 ||
                        (info.channel != 1 && info.channel != 2) ||
                        !wav_rate_allowed(info.sample_rate)) {
                        ESP_LOGW(TAG, "TTS PCM 格式不支持：rate=%u bits=%u ch=%u",
                                 (unsigned)info.sample_rate, (unsigned)info.bits_per_sample,
                                 (unsigned)info.channel);
                        s_counters[CNT_FORMAT_REJECT]++;
                        result = PLAY_ERR_FORMAT;
                        goto out;
                    }
                    if (info.sample_rate != winfo->sample_rate ||
                        info.channel != winfo->channels) {
                        ESP_LOGW(TAG, "WAV 头与解码器信息不一致：hdr=%u/%u dec=%u/%u",
                                 (unsigned)winfo->sample_rate, (unsigned)winfo->channels,
                                 (unsigned)info.sample_rate, (unsigned)info.channel);
                        result = PLAY_ERR_FORMAT;
                        goto out;
                    }
                    rate = info.sample_rate;
                    bits = info.bits_per_sample;
                    ch = info.channel;
                    esp_err_t aerr = audio_out_voice_prepare_play(rate, bits, ch);
                    if (aerr != ESP_OK) {
                        ESP_LOGE(TAG, "TTS 输出配置失败：%s", esp_err_to_name(aerr));
                        result = (aerr == ESP_ERR_INVALID_STATE) ? PLAY_ERR_DEVICE
                                                                  : PLAY_ERR_IO;
                        goto out;
                    }
                    info_ready = true;
                    s_play_start_ms = now_ms();
                    s_phase = PH_PLAY;
                    emit_state(UI_STATE_SPEAKING);
                    if (s_session_has_text) {
                        emit_subtitle(s_session_text, 120000);
                    }
                    ESP_LOGI(TAG, "play_start gen=%u pcm=%uHz/16bit/%uch",
                             (unsigned)s_gen, (unsigned)rate, (unsigned)ch);
                    ESP_LOGI(TAG, "I2S 播放开始 gen=%u（TTS %u B，立体声双声道输出）",
                             (unsigned)s_gen, (unsigned)s_tts_len);
                }
                if (out_frame.decoded_size % (2u * ch) != 0) {
                    ESP_LOGW(TAG, "解码输出非 PCM16 对齐：%u B ch=%u",
                             (unsigned)out_frame.decoded_size, (unsigned)ch);
                    result = PLAY_ERR_FORMAT;
                    goto out;
                }
                total_decoded += out_frame.decoded_size;
                play_result_t wr = voice_write_pcm(staging, dec_out,
                                                   out_frame.decoded_size, ch,
                                                   cancel_reason);
                if (wr != PLAY_OK) {
                    result = wr;
                    goto out;
                }
            }
            if (raw.consumed == 0) {
                if (out_frame.decoded_size == 0) {
                    ESP_LOGW(TAG, "解码器未消费输入且无输出，判定格式异常");
                    result = PLAY_ERR_FORMAT;
                    goto out;
                }
                break;
            }
            raw_ptr += raw.consumed;
            raw_len -= raw.consumed;
        }
        pos += chunk;
    }

    if (!info_ready || total_decoded == 0) {
        ESP_LOGW(TAG, "WAV 未解出有效 PCM（decoded=%u）", (unsigned)total_decoded);
        result = PLAY_ERR_FORMAT;
        goto out;
    }
    /* 解码 EOS 后等待 DMA 尾数据播完（有界 <=250ms），允许被取消打断。 */
    for (int waited = 0; waited < VOICE_DMA_DRAIN_MS; waited += 20) {
        voice_cancel_reason_t cr = (voice_cancel_reason_t)busy_poll_cancel(true);
        if (cr != VOICE_CANCEL_NONE) {
            if (cancel_reason) *cancel_reason = cr;
            result = PLAY_CANCEL;
            goto out;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    int64_t play_ms = now_ms() - s_play_start_ms;
    ESP_LOGI(TAG, "play_end gen=%u decoded=%u play_ms=%lld rate=%u ch=%u",
             (unsigned)s_gen, (unsigned)total_decoded, (long long)play_ms,
             (unsigned)rate, (unsigned)ch);
    result = PLAY_OK;

out:
    esp_audio_simple_dec_close(dec);
    heap_caps_free(dec_out);
    heap_caps_free(staging);
    return result;
}

/*---------------- 会话收尾 ----------------*/
static void capture_stop_and_wait(void)
{
    if (!s_capture_running) return;
    s_cap_stop = true;
    int64_t deadline = now_ms() + 1000;
    while (now_ms() < deadline) {
        cap_done_t m;
        if (s_cap_msg_q && xQueueReceive(s_cap_msg_q, &m, pdMS_TO_TICKS(20)) == pdTRUE) {
            if (m.gen == s_gen) {
                s_capture_running = false;
                return;
            }
        }
    }
    /* R3：停止采集超时。作废当前采集代次，让采集任务下次循环立即退出；
     * 同时清理队列/麦克风并把状态机强制收敛回 IDLE，避免卡在录音态。 */
    ESP_LOGE(TAG, "等待采集任务退出超时 gen=%u，强制复位采集与状态", (unsigned)s_gen);
    s_cap_active_gen = 0;
    s_capture_running = false;
    s_cap_stop = false;
    s_manual_end = false;
    drain_cap_msg_q();
    queues_reset();
    (void)audio_out_voice_mic_enable(false);
    s_phase = PH_IDLE;
    emit_state(UI_STATE_IDLE);
}

static void resume_airplay_if_needed(bool allow)
{
    if (!allow || s_pending_restart || s_audio_suppressed || s_alert_phase) {
        s_airplay_resume_wanted = false;
        return;
    }
    if (!airplay_esp32_session_active() || audio_out_airplay_active() ||
        !app_music_is_playing()) {
        /* 会话仍在但音乐处于暂停/空闲时不重新激活 44.1kHz 输出，避免再次抢占麦克风与唤醒。 */
        s_airplay_resume_wanted = false;
        return;
    }
    if (audio_out_airplay_stop_pending()) {
        /* 停写尚未确认：等 AirPlay 内部 100ms 重试清场后由 IDLE 再 begin，
         * 不在旧写任务上重开 44.1kHz，避免重复 begin/双写 DMA。 */
        s_airplay_resume_wanted = true;
        return;
    }
    esp_err_t err = audio_out_airplay_begin();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "语音结束恢复 AirPlay 失败：%s", esp_err_to_name(err));
        s_airplay_resume_wanted = true;
        s_airplay_resume_try_ms = now_ms() + 200;
    } else {
        s_airplay_resume_wanted = false;
    }
}

static void resume_airplay_retry_step(void)
{
    if (!s_airplay_resume_wanted) return;
    if (now_ms() < s_airplay_resume_try_ms) return;
    s_airplay_resume_try_ms = now_ms() + 200;
    resume_airplay_if_needed(true);
}

static void session_teardown(bool restore_airplay, bool close_ws)
{
    s_accept_gen = 0;      /* 先撤销回复接收代次，收尾期间的迟到 reply 不得再绑定当前会话 */
    if (s_capture_running) {
        capture_stop_and_wait();
    }
    queues_reset();
    if (!s_stt_end_sent && s_session_sent_frames > 0) {
        close_ws = true;   /* 服务端当前会话缓冲未清空：丢弃连接避免跨会话追加 */
    }
    if (s_tts_buf) {
        heap_caps_free(s_tts_buf);
        s_tts_buf = NULL;
        s_tts_len = 0;
    }
    audio_out_voice_release();
    resume_airplay_if_needed(restore_airplay);
    if (close_ws) {
        ws_close_handle();
        s_ws_backoff_ms = 1000;
        s_ws_next_try_ms = now_ms() + 1000;
    }
    s_phase = PH_IDLE;
    s_session_text[0] = '\0';
    s_session_url[0] = '\0';
    s_session_has_text = false;
    s_session_has_url = false;
    s_session_sent_frames = 0;
    s_stt_end_sent = false;
    s_manual_end = false;
    emit_state(UI_STATE_IDLE);
    ESP_LOGI(TAG, "会话结束 -> IDLE（gen=%u, internal=%u B largest=%u B PSRAM=%u B）",
             (unsigned)s_gen,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

/*---------------- 会话主流程 ----------------*/
static bool reply_is_dup(const voice_reply_t *r)
{
    if (r == NULL || r->url[0] == '\0') return false;
    if (s_last_reply_url[0] == '\0') return false;
    if (now_ms() - s_last_reply_ms > VOICE_REPLY_DEDUP_MS) return false;
    return strcmp(r->url, s_last_reply_url) == 0 &&
           strcmp(r->text, s_last_reply_text) == 0;
}

static void remember_reply(const voice_reply_t *r)
{
    copy_utf8(s_last_reply_text, sizeof(s_last_reply_text), r->text);
    copy_utf8(s_last_reply_url, sizeof(s_last_reply_url), r->url);
    s_last_reply_ms = now_ms();
}

static void discard_pending_replies(const char *why)
{
    if (!s_reply_q) return;
    voice_reply_t stale;
    while (xQueueReceive(s_reply_q, &stale, 0) == pdTRUE) {
        s_counters[CNT_LATE_REPLY]++;
        ESP_LOGD(TAG, "%s丢弃 reply（text_len=%u has_url=%d sid=%u）", why,
                 (unsigned)strlen(stale.text), stale.url[0] ? 1 : 0,
                 (unsigned)stale.session_id);
    }
}

static bool prepare_wait_canceled(uint32_t wait_ms)
{
    int64_t deadline = now_ms() + wait_ms;
    while (now_ms() < deadline) {
        if (s_force_cancel) return true;
        voice_cmd_t c;
        while (cmd_pop(&c)) {
            switch (c) {
            case VCMD_PTT:
                /* 准备阶段再次 PTT：结束当前准备并在主循环立刻开启新会话。 */
                s_pending_restart = true;
                return true;
            case VCMD_NET_DOWN:
                set_force_cancel(VOICE_CANCEL_NET);
                return true;
            case VCMD_ALERT_BEGIN:
                s_alert_phase = true;
                set_force_cancel(VOICE_CANCEL_ALERT);
                return true;
            case VCMD_FLIP_DOWN:
                s_audio_suppressed = true;
                set_force_cancel(VOICE_CANCEL_FLIP);
                return true;
            case VCMD_NET_UP:
                break;
            case VCMD_MQTT_UP:
                break;
            case VCMD_ALERT_END:
                s_alert_phase = false;
                break;
            case VCMD_FLIP_UP:
                s_audio_suppressed = false;
                break;
            default:
                break;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return s_force_cancel != false;
}

static bool cap_reason_normal(uint8_t reason)
{
    return reason == CAP_END_STOPPED || reason == CAP_END_VAD ||
           reason == CAP_END_MAX;
}

static void run_capture_phase(void)
{
    s_phase = PH_CAPTURE;
    s_capture_start_ms = now_ms();
    s_session_sent_frames = 0;
    s_session_sent_bytes = 0;
    s_stt_end_sent = false;
    s_accept_gen = 0;
    s_manual_end = false;
    s_cap_stop = false;
    queues_reset();
    drain_cap_msg_q();

    cap_start_t start = { .gen = s_gen };
    s_cap_active_gen = s_gen;
    s_capture_running = true;
    if (xQueueSend(s_cap_cmd_q, &start, 0) != pdTRUE) {
        s_capture_running = false;
        s_cap_active_gen = 0;
        emit_failed("录音失败");
        session_teardown(true, false);
        return;
    }
    ESP_LOGI(TAG, "采集开始 capture_start gen=%u mic_slot=%d(auto=%d) ws_connected=%d",
             (unsigned)s_gen, voice_ai_mic_slot_get(),
             CONFIG_HMI_VOICE_MIC_SLOT < 0 ? 1 : 0,
             (s_ws && s_ws_connected) ? 1 : 0);

    bool cap_done = false;
    bool cap_normal = false;
    cap_done_t done;
    memset(&done, 0, sizeof(done));
    bool ws_failed = false;
    int64_t last_rx = now_ms();
    int64_t last_upload_log_ms = last_rx;
    uint32_t last_upload_log_frames = 0;

    while (!cap_done) {
        uint8_t forced = pop_force_cancel();
        if (forced != VOICE_CANCEL_NONE) {
            if (forced == VOICE_CANCEL_FLIP) emit_toast("已静音");
            session_teardown(forced != VOICE_CANCEL_NET, true);
            return;
        }
        voice_cmd_t c;
        while (cmd_pop(&c)) {
            switch (c) {
            case VCMD_PTT:
                ESP_LOGI(TAG, "再次 PTT -> 结束录音 gen=%u（已上传 %u 帧）",
                         (unsigned)s_gen, (unsigned)s_session_sent_frames);
                s_manual_end = true;
                s_cap_stop = true;
                break;
            case VCMD_NET_DOWN:
                set_force_cancel(VOICE_CANCEL_NET);
                break;
            case VCMD_ALERT_BEGIN:
                s_alert_phase = true;
                set_force_cancel(VOICE_CANCEL_ALERT);
                break;
            case VCMD_FLIP_DOWN:
                s_audio_suppressed = true;
                set_force_cancel(VOICE_CANCEL_FLIP);
                break;
            case VCMD_NET_UP:
                break;
            case VCMD_MQTT_UP:
                break;
            case VCMD_ALERT_END:
                s_alert_phase = false;
                break;
            case VCMD_FLIP_UP:
                s_audio_suppressed = false;
                break;
            case VCMD_MQTT_DOWN:
                break;
            }
        }
        if (s_force_cancel) continue;

        cap_done_t msg;
        if (xQueueReceive(s_cap_msg_q, &msg, 0) == pdTRUE && msg.gen == s_gen) {
            done = msg;
            cap_done = true;
            cap_normal = cap_reason_normal(msg.reason);
            s_capture_running = false;
        }
        if (cap_done && !cap_normal) {
            break;   /* 溢出/错误/无语音/太短：不再发送剩余帧 */
        }

        uint8_t idx;
        if (xQueueReceive(s_ready_q, &idx, 0) == pdTRUE) {
            last_rx = now_ms();
            uint16_t wire_len = s_slots[idx].len;
            if (!ws_send_binary_slot(idx)) {
                ws_failed = true;
                break;
            }
            s_session_sent_frames++;
            s_session_sent_bytes += wire_len;
            int64_t now = now_ms();
            if (s_session_sent_frames == 1 ||
                ((s_session_sent_frames % 10) == 0 &&
                 (s_session_sent_frames - last_upload_log_frames >= 10 ||
                  now - last_upload_log_ms >= 1000))) {
                ESP_LOGI(TAG, "上传进度 gen=%u frames=%u wire_bytes=%u elapsed_ms=%lld",
                         (unsigned)s_gen, (unsigned)s_session_sent_frames,
                         (unsigned)s_session_sent_bytes,
                         (long long)(now - s_capture_start_ms));
                last_upload_log_frames = s_session_sent_frames;
                last_upload_log_ms = now;
            }
            xQueueSend(s_free_q, &idx, 0);
            continue;
        }
        /* 采集结束事件已到：把已入队的最后几帧在 2s 内排空 */
        if (cap_done) {
            break;
        }
        if (now_ms() - s_capture_start_ms > VOICE_MAX_CAPTURE_MS + 3000) {
            ESP_LOGE(TAG, "采集任务超过最大时长+3s 仍未返回完成事件，强制失败");
            emit_failed("录音失败");
            session_teardown(true, true);
            return;
        }
        if (now_ms() - last_rx > 1000 && !s_capture_running) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (ws_failed) {
        s_cap_stop = true;
        capture_stop_and_wait();
        emit_failed("网络不稳定，请重试");
        session_teardown(true, true);
        return;
    }

    if (cap_done && cap_normal) {
        /* 排空采集任务在 DONE 前已入队的帧，总预算 2s */
        int64_t drain_deadline = now_ms() + 2000;
        uint8_t idx;
        while (xQueueReceive(s_ready_q, &idx, 0) == pdTRUE) {
            uint8_t forced_now = pop_force_cancel();
            if (forced_now != VOICE_CANCEL_NONE) {
                if (forced_now == VOICE_CANCEL_FLIP) emit_toast("已静音");
                session_teardown(forced_now != VOICE_CANCEL_NET, true);
                return;
            }
            if (now_ms() >= drain_deadline) {
                emit_failed("网络不稳定，请重试");
                session_teardown(true, true);
                return;
            }
            if (!ws_send_binary_slot(idx)) {
                emit_failed("网络不稳定，请重试");
                session_teardown(true, true);
                return;
            }
            s_session_sent_frames++;
            s_session_sent_bytes += s_slots[idx].len;
            xQueueSend(s_free_q, &idx, 0);
        }
        uint8_t forced = pop_force_cancel();
        if (forced != VOICE_CANCEL_NONE) {
            if (forced == VOICE_CANCEL_FLIP) emit_toast("已静音");
            session_teardown(forced != VOICE_CANCEL_NET, true);
            return;
        }
    }

    if (!cap_done) {
        emit_failed("录音失败");
        session_teardown(true, true);
        return;
    }

    /* 采集完成：关闭 RX，之后保持 VOICE 所有权进入等待/dwn/播放。 */
    if (audio_out_voice_mic_enable(false) != ESP_OK) {
        ESP_LOGW(TAG, "关闭录音口失败");
    }

    if (done.reason == CAP_END_READ_ERR || done.reason == CAP_END_ZERO_ERR) {
        emit_failed("麦克风不可用");
        session_teardown(true, true);
        return;
    }
    if (done.reason == CAP_END_ENC_ERR || done.reason == CAP_END_QUEUE_OVERFLOW ||
        done.reason == CAP_END_MEM_ERR) {
        if (done.reason == CAP_END_QUEUE_OVERFLOW) s_counters[CNT_QUEUE_OVERFLOW]++;
        emit_failed(done.reason == CAP_END_QUEUE_OVERFLOW
                        ? "网络不稳定，请重试" : "录音失败");
        session_teardown(true, true);
        return;
    }
    if (done.reason == CAP_END_NO_SPEECH) {
        s_counters[CNT_NO_SPEECH]++;
        emit_failed("没有听到声音");
        session_teardown(true, true);
        return;
    }
    if (done.reason == CAP_END_TOO_SHORT) {
        s_counters[CNT_TOO_SHORT]++;
        emit_failed("说话时间太短");
        session_teardown(true, true);
        return;
    }
    ESP_LOGI(TAG, "录音结束汇总 gen=%u 原因=%s 平均语音RMS=%u 底噪floor=%u 时长_ms=%lld frames=%u",
             (unsigned)s_gen, cap_end_reason_str(done.reason, s_manual_end),
             (unsigned)done.avg_speech_rms, (unsigned)done.noise_floor_rms,
             (long long)(now_ms() - s_capture_start_ms), (unsigned)done.frames);

    if (s_session_sent_frames == 0) {
        ESP_LOGW(TAG, "无有效 Opus 帧可上传（DTX 全静音），不发送 stt_end");
        emit_failed("没有听到声音");
        session_teardown(true, true);
        return;
    }

    if (!ws_send_text("{\"type\":\"stt_end\"}")) {
        /* R2：stt_end 发送失败明确走失败路径：提示并回 IDLE，绝不当作成功继续等 TTS。
         * 传输失败可能发生在服务端已收到结束或稍后仍发布旧 reply 的边界上，
         * 因此同时进入未决回复隔离期，隔离内新 PTT 拒绝上传、旧 reply 到达即丢弃。 */
        int64_t fail_ms = now_ms();
        s_quarantine = true;
        s_quarantine_until_ms = fail_ms + VOICE_REPLY_TIMEOUT_MS;
        s_discard_until_ms = s_quarantine_until_ms + VOICE_DISCARD_LATE_MS;
        s_accept_gen = 0;
        ESP_LOGW(TAG, "stt_end 发送失败 gen=%u -> 失败并隔离到 %lld ms",
                 (unsigned)s_gen, (long long)s_quarantine_until_ms);
        emit_failed("语音服务连接失败");
        session_teardown(true, true);
        return;
    }
    s_stt_end_sent = true;
    s_stt_end_ms = now_ms();
    s_reply_deadline_ms = s_stt_end_ms + VOICE_REPLY_TIMEOUT_MS;
    /* R1：stt_end 之前到达的 reply 都属于旧会话/主动消息，不得作为本轮回复。 */
    discard_pending_replies("stt_end 前旧 reply ");
    s_accept_gen = s_gen;
    s_phase = PH_WAIT_REPLY;
    emit_state(UI_STATE_THINKING);
    ESP_LOGI(TAG, "上传完成 -> stt_end gen=%u frames=%u wire_bytes=%u opus_bytes=%u "
             "record_ms=%lld（等待 reply 60s）",
             (unsigned)s_gen, (unsigned)s_session_sent_frames,
             (unsigned)s_session_sent_bytes, (unsigned)done.bytes,
             (long long)(s_stt_end_ms - s_capture_start_ms));
}

static void wait_reply_and_play(void)
{
    voice_reply_t reply;
    memset(&reply, 0, sizeof(reply));
    bool got_reply = false;

    while (!got_reply) {
        uint8_t forced = pop_force_cancel();
        if (forced == VOICE_CANCEL_NONE && s_force_cancel) {
            forced = pop_force_cancel();
        }
        if (forced != VOICE_CANCEL_NONE) {
            /* 已发 stt_end：异常提前结束进入未决回复隔离直到原 60s deadline */
            s_quarantine = true;
            s_quarantine_until_ms = s_reply_deadline_ms;
            s_discard_until_ms = s_reply_deadline_ms + VOICE_DISCARD_LATE_MS;
            if (forced == VOICE_CANCEL_MQTT || forced == VOICE_CANCEL_NET) {
                emit_toast("回复通道断开");
            } else if (forced == VOICE_CANCEL_FLIP) {
                emit_toast("已静音");
            }
            ESP_LOGW(TAG, "WAIT_REPLY 异常取消 reason=%u，隔离到原 deadline，旧 reply 到达将丢弃",
                     (unsigned)forced);
            session_teardown(forced != VOICE_CANCEL_NET && forced != VOICE_CANCEL_ALERT &&
                                 forced != VOICE_CANCEL_FLIP,
                             forced == VOICE_CANCEL_NET);
            return;
        }
        voice_cmd_t c;
        while (cmd_pop(&c)) {
            switch (c) {
            case VCMD_PTT:
                emit_toast("正在思考");
                break;
            case VCMD_NET_DOWN:
                set_force_cancel(VOICE_CANCEL_NET);
                break;
            case VCMD_MQTT_DOWN:
                set_force_cancel(VOICE_CANCEL_MQTT);
                break;
            case VCMD_ALERT_BEGIN:
                s_alert_phase = true;
                set_force_cancel(VOICE_CANCEL_ALERT);
                break;
            case VCMD_FLIP_DOWN:
                s_audio_suppressed = true;
                set_force_cancel(VOICE_CANCEL_FLIP);
                break;
            case VCMD_NET_UP:
                break;
            case VCMD_MQTT_UP:
                break;
            case VCMD_ALERT_END:
                s_alert_phase = false;
                break;
            case VCMD_FLIP_UP:
                s_audio_suppressed = false;
                break;
            }
        }
        if (s_force_cancel) continue;

        if (s_reply_q && xQueueReceive(s_reply_q, &reply, 0) == pdTRUE) {
            /* R1：只接受当前会话代次在 stt_end 之后到达的 reply；
             * 旧会话/隔离期/未绑定代次的过期 reply 一律丢弃。 */
            if (reply.session_id != s_gen || reply.recv_ms < s_wake_ms) {
                s_counters[CNT_LATE_REPLY]++;
                ESP_LOGW(TAG, "丢弃过期 reply：sid=%u gen=%u recv_ms=%lld wake_ms=%lld",
                         (unsigned)reply.session_id, (unsigned)s_gen,
                         (long long)reply.recv_ms, (long long)s_wake_ms);
                memset(&reply, 0, sizeof(reply));
                continue;
            }
            if (reply_is_dup(&reply)) {
                s_counters[CNT_DUP_REPLY]++;
                ESP_LOGI(TAG, "重复 reply（text+tts_url 60s 去重）丢弃");
                memset(&reply, 0, sizeof(reply));
                continue;
            }
            got_reply = true;
            break;
        }
        if (now_ms() >= s_reply_deadline_ms) {
            ESP_LOGW(TAG, "等待 reply 60s 超时 gen=%u", (unsigned)s_gen);
            emit_failed("服务超时");
            s_quarantine = false;
            s_discard_until_ms = now_ms() + VOICE_DISCARD_LATE_MS;
            session_teardown(true, false);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    s_reply_ms = now_ms();
    remember_reply(&reply);
    copy_utf8(s_session_text, sizeof(s_session_text), reply.text);
    copy_utf8(s_session_url, sizeof(s_session_url), reply.url);
    s_session_has_text = s_session_text[0] != '\0';
    s_session_has_url = s_session_url[0] != '\0';
    ESP_LOGI(TAG, "STT/回复结果 reply gen=%u rtt_ms=%lld user=%s text_len=%u has_url=%d text=\"%.120s\" url=%s",
             (unsigned)s_gen, (long long)(s_reply_ms - s_stt_end_ms),
             reply.user[0] ? reply.user : "(空)",
             (unsigned)strlen(s_session_text), s_session_has_url ? 1 : 0,
             s_session_text, s_session_has_url ? s_session_url : "(无)");

    /* 文本先到先显示；文本-only 至少保留 4s，有 URL 则保持到播放结束。 */
    if (s_session_has_text) {
        emit_subtitle(s_session_text, s_session_has_url ? 120000 : 4000);
    }

    if (reply.url_rejected && !s_session_has_url) {
        ESP_LOGW(TAG, "tts_url 被白名单拒绝：文本保留，提示语音播放失败");
        emit_failed("语音播放失败");
        if (s_session_has_text) emit_subtitle(s_session_text, 4000);
        session_teardown(true, false);
        return;
    }

    if (!s_session_has_url) {
        ESP_LOGI(TAG, "reply 无 tts_url：文本-only，不播放假旋律");
        session_teardown(true, false);
        return;
    }

    s_phase = PH_DOWNLOAD;
    int64_t dl_deadline = now_ms() + VOICE_TTS_DEADLINE_MS;
    voice_cancel_reason_t cancel = VOICE_CANCEL_NONE;
    int http_status = 0;
    ESP_LOGI(TAG, "TTS 下载开始 gen=%u url=%s deadline_ms=%d",
             (unsigned)s_gen, s_session_url, VOICE_TTS_DEADLINE_MS);
    dl_result_t dl = tts_download(s_session_url, dl_deadline, &cancel, &http_status);
    if (dl == DL_CANCEL) {
        if (cancel == VOICE_CANCEL_RESTART) {
            ESP_LOGI(TAG, "下载阶段新 PTT：取消下载并开始新会话");
            s_pending_restart = true;
            session_teardown(false, false);
        } else {
            if (cancel == VOICE_CANCEL_NET) emit_failed("网络离线，语音不可用");
            else if (cancel == VOICE_CANCEL_FLIP) emit_toast("已静音");
            if (s_session_has_text) emit_subtitle(s_session_text, 4000);
            session_teardown(cancel != VOICE_CANCEL_NET &&
                                 cancel != VOICE_CANCEL_ALERT &&
                                 cancel != VOICE_CANCEL_FLIP,
                             cancel == VOICE_CANCEL_NET);
        }
        return;
    }
    if (dl != DL_OK) {
        const char *msg = (dl == DL_FAIL_MEM) ? "资源不足，请稍后重试" : "语音播放失败";
        ESP_LOGW(TAG, "TTS 下载失败 result=%d status=%d", (int)dl, http_status);
        emit_failed(msg);
        if (s_session_has_text) emit_subtitle(s_session_text, 4000);
        session_teardown(true, false);
        return;
    }
    s_download_ms = now_ms();
    ESP_LOGI(TAG, "download_done gen=%u bytes=%u elapsed_ms=%lld",
             (unsigned)s_gen, (unsigned)s_tts_len,
             (long long)(s_download_ms - s_reply_ms));

    wav_info_t winfo;
    bool wav_ok = wav_parse_strict(s_tts_buf, s_tts_len, &winfo);
    if (!wav_ok) {
        s_counters[CNT_FORMAT_REJECT]++;
        ESP_LOGW(TAG, "TTS 文件不是受支持的 PCM16 WAV（%u B），拒绝写入 I2S",
                 (unsigned)s_tts_len);
        emit_failed("音频格式不支持");
        if (s_session_has_text) emit_subtitle(s_session_text, 4000);
        session_teardown(true, false);
        return;
    }
    ESP_LOGI(TAG, "WAV 校验通过：rate=%u bits=%u ch=%u data_off=%u data_len=%u",
             (unsigned)winfo.sample_rate, (unsigned)winfo.bits,
             (unsigned)winfo.channels, (unsigned)winfo.data_off,
             (unsigned)winfo.data_len);

    s_phase = PH_PLAY;
    play_result_t pr = voice_play_wav(&winfo, &cancel);
    if (pr == PLAY_CANCEL) {
        if (cancel == VOICE_CANCEL_RESTART) {
            ESP_LOGI(TAG, "SPEAKING 中再次 PTT：停止旧播放并开启新会话");
            s_pending_restart = true;
            session_teardown(false, false);
        } else {
            if (cancel == VOICE_CANCEL_NET) emit_failed("网络离线，语音不可用");
            else if (cancel == VOICE_CANCEL_FLIP) emit_toast("已静音");
            if (s_session_has_text) emit_subtitle(s_session_text, 4000);
            session_teardown(cancel != VOICE_CANCEL_NET &&
                                 cancel != VOICE_CANCEL_ALERT &&
                                 cancel != VOICE_CANCEL_FLIP,
                             cancel == VOICE_CANCEL_NET);
        }
        return;
    }
    if (pr != PLAY_OK) {
        const char *msg = "语音播放失败";
        if (pr == PLAY_ERR_FORMAT) msg = "音频格式不支持";
        else if (pr == PLAY_ERR_DEVICE) msg = "音频设备忙";
        ESP_LOGW(TAG, "TTS 播放失败 result=%d", (int)pr);
        emit_failed(msg);
        if (s_session_has_text) emit_subtitle(s_session_text, 4000);
        session_teardown(true, false);
        return;
    }
    /* 播放结束：字幕从播放结束再保留至少 2s。 */
    if (s_session_has_text) {
        emit_subtitle(s_session_text, 2000);
    }
    session_teardown(true, false);
}

static bool session_prepare_and_start(void)
{
    if (!s_voice_ready || !ws_config_valid()) {
        ESP_LOGW(TAG, "PTT 被拒绝：语音未就绪/配置为空（ready=%d host=%s port=%d）",
                 s_voice_ready ? 1 : 0,
                 CONFIG_HMI_CHOBIST_HOST[0] ? CONFIG_HMI_CHOBIST_HOST : "(空)",
                 VOICE_WS_PORT);
        emit_failed("语音服务未配置");
        return false;
    }
    if (s_alert_phase) {
        ESP_LOGI(TAG, "PTT 忽略：告警播报占用中");
        return false;
    }
    if (s_audio_suppressed) {
        ESP_LOGI(TAG, "PTT 被拒绝：屏幕朝下静音中");
        emit_failed("已静音");
        return false;
    }
    int64_t now = now_ms();
    if (s_quarantine) {
        if (now < s_quarantine_until_ms) {
            ESP_LOGI(TAG, "PTT 被拒绝：未决回复隔离期剩余 %lld ms",
                     (long long)(s_quarantine_until_ms - now));
            emit_toast("正在等待回复结束，请稍后再试");
            return false;
        }
        s_quarantine = false;
        ESP_LOGI(TAG, "未决回复隔离期到期解除");
    }
    if (!wifi_net_is_connected()) {
        ESP_LOGW(TAG, "PTT 被拒绝：Wi-Fi 未连接");
        emit_failed("网络离线，语音不可用");
        return false;
    }
    if (!mijia_service_is_connected()) {
        ESP_LOGW(TAG, "PTT 被拒绝：MQTT 未连接（home/agent/reply 通道不可用）");
        emit_failed("语音服务连接失败");
        return false;
    }

    s_force_cancel = false;
    s_force_cancel_reason = 0;
    s_pending_restart = false;
    s_quarantine = false;
    s_gen++;
    if (s_gen == 0) s_gen = 1;
    s_accept_gen = 0;
    s_wake_ms = now;
    s_phase = PH_PREPARE;
    s_session_text[0] = '\0';
    s_session_url[0] = '\0';
    s_session_has_text = false;
    s_session_has_url = false;
    s_session_sent_frames = 0;
    s_stt_end_sent = false;
    /* 上一轮迟到 reply 在尚未 stt_end 的当前会话开始前丢弃 */
    discard_pending_replies("新会话前丢弃迟到/主动 reply ");
    emit_state(UI_STATE_LISTENING);
    emit_ripple();
    ESP_LOGI(TAG, "wake gen=%u ptt 进入 LISTENING（mic_slot=%d）", (unsigned)s_gen,
             voice_ai_mic_slot_get());

    /* AirPlay 正在播放：先确认停写并保留会话锚点；有界重试 100ms。 */
    if (audio_out_airplay_active()) {
        bool paused = false;
        for (int i = 0; i < 3; i++) {
            esp_err_t err = audio_out_airplay_pause();
            if (err == ESP_OK) {
                paused = true;
                break;
            }
            ESP_LOGW(TAG, "AirPlay 停写未确认（%d/3）：%s", i + 1, esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (!paused) {
            emit_failed("音频设备忙");
            /* 停写未确认（audio_out pending）：不立即 resume begin；标记待恢复，
             * 等 AirPlay 内部清场完成后再由 IDLE 重试切换，避免重复 begin/双写 DMA。 */
            s_airplay_resume_wanted = airplay_esp32_session_active() &&
                                      app_music_is_playing() &&
                                      !s_audio_suppressed && !s_alert_phase;
            s_airplay_resume_try_ms = now_ms() + 200;
            session_teardown(false, false);
            return false;
        }
    }

    if (audio_out_voice_acquire() != ESP_OK) {
        ESP_LOGW(TAG, "PTT 被拒绝：audio_out_voice_acquire 失败（AirPlay/告警/设备忙）");
        emit_failed("音频设备忙");
        session_teardown(true, false);
        return false;
    }
    tone_play(TONE_DING);
    if (prepare_wait_canceled(VOICE_DING_WAIT_MS)) {
        ESP_LOGI(TAG, "准备阶段被取消/再次 PTT（pending_restart=%d）",
                 s_pending_restart ? 1 : 0);
        (void)pop_force_cancel();
        session_teardown(true, false);
        return false;
    }

    if (!ws_ensure_for_session()) {
        ESP_LOGW(TAG, "PTT 失败：WS %s:%d%s 连接/hello 失败",
                 CONFIG_HMI_CHOBIST_HOST, VOICE_WS_PORT, VOICE_WS_PATH);
        emit_failed("语音服务连接失败");
        session_teardown(true, false);
        return false;
    }
    if (s_force_cancel) {
        (void)pop_force_cancel();
        session_teardown(true, true);
        return false;
    }
    if (audio_out_voice_mic_enable(true) != ESP_OK) {
        ESP_LOGW(TAG, "PTT 失败：开启录音口失败");
        emit_failed("录音失败");
        session_teardown(true, false);
        return false;
    }
    return true;
}

static void run_session(void)
{
    if (!session_prepare_and_start()) {
        s_phase = PH_IDLE;
        return;
    }
    ESP_LOGI(TAG, "capture_start_prepare_ms=%lld",
             (long long)(now_ms() - s_wake_ms));
    run_capture_phase();
    if (s_phase == PH_WAIT_REPLY) {
        wait_reply_and_play();
    }
}

/*---------------- 会话任务 ----------------*/
static void process_idle_replies(void)
{
    if (!s_reply_q) return;
    voice_reply_t r;
    while (xQueueReceive(s_reply_q, &r, 0) == pdTRUE) {
        if (s_quarantine) {
            s_quarantine = false;
            s_counters[CNT_LATE_REPLY]++;
            ESP_LOGI(TAG, "隔离期内旧 reply 到达：丢弃并解除隔离（不发声、不显示）");
            continue;
        }
        if (now_ms() < s_discard_until_ms) {
            s_counters[CNT_LATE_REPLY]++;
            ESP_LOGI(TAG, "迟到 reply 丢弃（超时后窗口内不突然发声）");
            continue;
        }
        if (r.session_id != 0) {
            s_counters[CNT_LATE_REPLY]++;
            ESP_LOGW(TAG, "IDLE 丢弃仍带会话绑定的过期 reply sid=%u",
                     (unsigned)r.session_id);
            continue;
        }
        if (reply_is_dup(&r)) {
            s_counters[CNT_DUP_REPLY]++;
            ESP_LOGI(TAG, "主动文本重复丢弃");
            continue;
        }
        if (r.text[0] != '\0') {
            /* IDLE 主动消息：只显示文本，不自动下载或播放 */
            remember_reply(&r);
            emit_subtitle(r.text, 4000);
            ESP_LOGI(TAG, "IDLE 主动文本显示（text_len=%u，不播放）",
                     (unsigned)strlen(r.text));
        } else {
            ESP_LOGI(TAG, "IDLE 无 text 的 reply 丢弃（不自动播放 tts_url）");
        }
    }
}

static void voice_session_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "[stack] voice_sess 启动 HWM=%u B（栈 32768 B）",
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    for (;;) {
        if (s_phase != PH_IDLE) {
            run_session();
            continue;
        }

        /* IDLE：处理命令、主动文本、隔离期与后台 WS 重连。 */
        voice_cmd_t c;
        bool started = false;
        while (cmd_pop(&c)) {
            switch (c) {
            case VCMD_PTT:
                ESP_LOGI(TAG, "IDLE 收到 VCMD_PTT（phase=IDLE pending_restart=%d）",
                         s_pending_restart ? 1 : 0);
                if (!s_pending_restart) {
                    started = true;
                }
                break;
            case VCMD_NET_UP:
                clear_force_cancel_if(VOICE_CANCEL_NET);
                s_ws_backoff_ms = 1000;
                s_ws_next_try_ms = 0;
                break;
            case VCMD_NET_DOWN:
                ws_close_handle();
                s_ws_backoff_ms = 1000;
                s_ws_next_try_ms = now_ms() + 1000;
                break;
            case VCMD_MQTT_UP:
                clear_force_cancel_if(VOICE_CANCEL_MQTT);
                break;
            case VCMD_MQTT_DOWN:
                break;
            case VCMD_ALERT_BEGIN:
                s_alert_phase = true;
                break;
            case VCMD_ALERT_END:
                s_alert_phase = false;
                clear_force_cancel_if(VOICE_CANCEL_ALERT);
                break;
            case VCMD_FLIP_DOWN:
                s_audio_suppressed = true;
                break;
            case VCMD_FLIP_UP:
                s_audio_suppressed = false;
                clear_force_cancel_if(VOICE_CANCEL_FLIP);
                resume_airplay_if_needed(true);
                break;
            }
        }
        process_idle_replies();
        if (s_quarantine && now_ms() >= s_quarantine_until_ms) {
            s_quarantine = false;
            ESP_LOGI(TAG, "未决回复隔离期到期解除（无旧 reply）");
        }
        if (started || s_pending_restart) {
            s_pending_restart = false;
            run_session();
            continue;
        }
        resume_airplay_retry_step();
        ws_idle_reconnect_step();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/*---------------- 对外入口 ----------------*/
bool voice_ai_is_idle(void)
{
    return s_phase == PH_IDLE && !s_capture_running && !audio_out_voice_active();
}

int voice_ai_mic_slot_get(void)
{
    int cfg = CONFIG_HMI_VOICE_MIC_SLOT;
    if (cfg >= 0 && cfg < 4) return cfg;
    int rt = s_runtime_mic_slot;
    return (rt >= 0 && rt < 4) ? rt : 0;
}

void voice_ai_set_auto_mic_slot(int slot)
{
    if (CONFIG_HMI_VOICE_MIC_SLOT >= 0) return;
    if (slot >= 0 && slot < 4) s_runtime_mic_slot = slot;
}

void voice_ai_force_cancel_busy(const char *reason)
{
    if (s_phase == PH_IDLE && !s_capture_running) return;
    ESP_LOGW(TAG, "超时兜底取消语音会话（reason=%s，phase=%d）",
             reason ? reason : "watchdog", (int)s_phase);
    set_force_cancel(VOICE_CANCEL_NET);
}

void voice_ai_ptt(void)
{
    ESP_LOGI(TAG, "voice_ai_ptt：投递 VCMD_PTT（phase=%d ready=%d wifi=%d mqtt=%d）",
             (int)s_phase, s_voice_ready ? 1 : 0,
             wifi_net_is_connected() ? 1 : 0,
             mijia_service_is_connected() ? 1 : 0);
    if (s_cmd_q == NULL || !s_voice_ready) {
        ESP_LOGE(TAG, "voice_ai_ptt 丢弃：voice_ai 未就绪（q=%p ready=%d）",
                 (void *)s_cmd_q, s_voice_ready ? 1 : 0);
        return;
    }
    cmd_push(VCMD_PTT);
}

void voice_ai_on_net(bool up)
{
    if (up) {
        cmd_push(VCMD_NET_UP);
    } else {
        set_force_cancel(VOICE_CANCEL_NET);
        cmd_push(VCMD_NET_DOWN);
    }
}

void voice_ai_on_mqtt(bool up)
{
    cmd_push(up ? VCMD_MQTT_UP : VCMD_MQTT_DOWN);
}

void voice_ai_alert_begin(void)
{
    s_alert_phase = true;
    set_force_cancel(VOICE_CANCEL_ALERT);
    audio_out_voice_abort();
    cmd_push(VCMD_ALERT_BEGIN);
}

void voice_ai_alert_end(void)
{
    s_alert_phase = false;
    cmd_push(VCMD_ALERT_END);
}

void voice_ai_on_flip(bool down)
{
    if (down) {
        s_audio_suppressed = true;
        set_force_cancel(VOICE_CANCEL_FLIP);
        audio_out_voice_abort();
        cmd_push(VCMD_FLIP_DOWN);
    } else {
        s_audio_suppressed = false;
        cmd_push(VCMD_FLIP_UP);
    }
}

bool voice_ai_start(void)
{
    if (s_session_task != NULL) return true;
    s_voice_ready = false;
    if (!ws_config_valid()) {
        ESP_LOGW(TAG, "语音配置无效：CONFIG_HMI_VOICE_ENABLED=%d host='%s' ws_port=%d"
                 "（PTT 会被拒绝，检查 menuconfig/Kconfig）",
                 CONFIG_HMI_VOICE_ENABLED,
                 CONFIG_HMI_CHOBIST_HOST[0] ? CONFIG_HMI_CHOBIST_HOST : "(空)",
                 VOICE_WS_PORT);
    }

    esp_audio_err_t aer = esp_audio_dec_register_default();
    if (aer != ESP_AUDIO_ERR_OK) {
        ESP_LOGW(TAG, "音频解码器默认注册返回 %d", (int)aer);
    }
    esp_audio_err_t ser = esp_audio_simple_dec_register_default();
    if (ser != ESP_AUDIO_ERR_OK) {
        ESP_LOGW(TAG, "simple decoder 默认注册返回 %d", (int)ser);
    }

    s_cmd_q = xQueueCreate(16, sizeof(voice_cmd_t));
    s_reply_q = xQueueCreate(4, sizeof(voice_reply_t));
    s_cap_cmd_q = xQueueCreate(2, sizeof(cap_start_t));
    s_cap_msg_q = xQueueCreate(2, sizeof(cap_done_t));
    s_free_q = xQueueCreate(VOICE_OPUS_SLOTS, sizeof(uint8_t));
    s_ready_q = xQueueCreate(VOICE_OPUS_SLOTS, sizeof(uint8_t));
    s_slots = heap_caps_calloc(VOICE_OPUS_SLOTS, sizeof(opus_slot_t),
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_cmd_q == NULL || s_reply_q == NULL || s_cap_cmd_q == NULL ||
        s_cap_msg_q == NULL || s_free_q == NULL || s_ready_q == NULL ||
        s_slots == NULL) {
        ESP_LOGE(TAG, "语音链路队列/槽位分配失败（%u B）",
                 (unsigned)(VOICE_OPUS_SLOTS * sizeof(opus_slot_t)));
        return false;
    }
    queues_reset();

    BaseType_t ok = hmi_task_create_psram(voice_session_task, "voice_sess",
                                          32768, NULL, 4, &s_session_task,
                                          VOICE_CORE_AUDIO);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "voice_sess 任务创建失败");
        s_session_task = NULL;
        return false;
    }
    ok = hmi_task_create_psram(capture_task, "voice_cap", 32768, NULL, 6,
                               &s_capture_task, VOICE_CORE_AUDIO);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "voice_cap 任务创建失败");
        s_voice_ready = false;
        if (s_session_task != NULL) {
            vTaskDelete(s_session_task);
            s_session_task = NULL;
        }
        return false;
    }
    /* 队列、槽位和两个任务均就绪后才允许后台 WS 重连/会话连接。 */
    s_voice_ready = true;
    ESP_LOGI(TAG, "voice_ai 启动：host=%s ws_port=%d mic_slot=%d vad=%d "
             "（WS /ws + BP3/Opus 上传，MQTT reply，WAV 下载）",
             ws_config_valid() ? CONFIG_HMI_CHOBIST_HOST : "(未配置)",
             VOICE_WS_PORT, voice_ai_mic_slot_get(),
             CONFIG_HMI_VOICE_VAD_ENABLE ? 1 : 0);
    ESP_LOGI(TAG, "[mem] voice init: internal=%u B (largest %u B) PSRAM=%u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return true;
}
