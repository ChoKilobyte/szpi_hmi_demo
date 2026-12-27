/*
 * airplay_esp32.c —— AirPlay 组件与 HMI 工程的胶水层
 *
 * 职责：
 *   1. 收 main 注入的 I2S TX 句柄与音频钩子，转交给 audio_output 后端；
 *   2. 网络就绪后拉起 AirPlay 服务（PTP / HAP / 音频接收 / mDNS / RTSP）；
 *   3. 订阅上游的 rtsp_events 观察者，把会话生命周期、元数据、进度、封面
 *      转成 airplay_evt_cb_t 回调（main 再转成意图总线）；
 *   4. 会话边界切 I2S 采样率与录音口（独立任务，避免阻塞 RTSP 任务）；
 *   5. 每秒打印一行诊断（PTP/锚点/缓冲/输出计数），用于现场定位"没声音"。
 *
 * 会话开始的触发源有三路（任一即可，避免依赖单一 RTSP 命令：
 *   - RTSP 事件通道接入（AirPlay 2 客户端必开）
 *   - RTSP PLAYING（RECORD/PLAY 之后）
 *   - 看门狗：收到第一个音频包（兜底，任何发送端流程都能覆盖）
 */

#include "airplay_esp32.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "artwork.h"
#include "airplay_tasks.h"
#include "audio_output.h"
#include "audio_receiver.h"
#include "dac.h"
#include "dacp_client.h"
#include "hap.h"
#include "led.h"
#include "mdns_airplay.h"
#include "playback_control.h"
#include "ptp_clock.h"
#include "rtsp_events.h"
#include "rtsp_server.h"
#include "settings.h"

static const char *TAG = "airplay";

typedef enum {
    SESSION_CMD_BEGIN = 0,
    SESSION_CMD_END,
    SESSION_CMD_RETRY_END,
} session_cmd_t;

static airplay_config_t s_cfg;
static bool s_inited = false;
static bool s_running = false;
static volatile bool s_session_active = false;
static volatile bool s_rtsp_connected = false;
static QueueHandle_t s_session_q = NULL;
static atomic_flag s_diag_dumping = ATOMIC_FLAG_INIT;
static volatile bool s_stop_retry_pending = false;

/* 看门狗：用音频包计数判断"真的有流"，不依赖 RTSP 命令时序 */
static uint32_t s_last_packets = 0;
static int64_t s_last_packet_us = 0;
static int64_t s_session_start_us = 0;
static int64_t s_last_diag_us = 0;
static uint32_t s_last_artwork_version = 0;

/*---------------- 供组件内部（audio_output.c 等）取用 ----------------*/

void *airplay_get_i2s_tx_handle(void)
{
    return s_cfg.i2s_tx_handle;
}

esp_err_t airplay_esp32_set_output_mute(bool mute)
{
    return s_cfg.audio_mute ? s_cfg.audio_mute(mute) : ESP_OK;
}

size_t airplay_esp32_copy_artwork(uint8_t *dst, size_t cap)
{
    size_t len = 0;
    uint32_t ver = 0;
    if (artwork_copy(dst, cap, &len, &ver) != ESP_OK) {
        return 0;
    }
    return len;
}

/*---------------- 诊断 ----------------*/

static uint32_t diag_delta(uint32_t current, uint32_t previous)
{
    /* 输出计数器在新会话清零；接收侧计数器也可能在 SETUP 时重置。 */
    return current >= previous ? current - previous : current;
}

void airplay_esp32_dump_diag(void)
{
    static audio_output_diag_t prev_od;
    static audio_receiver_timing_info_t prev_ti;
    static audio_stats_t prev_st;
    audio_receiver_timing_info_t ti;
    audio_output_diag_t od;
    audio_stats_t st;
    ptp_stats_t ps;

    /* 分钟 dump 与会话边界 dump 可能并发；静态原子标志不消耗内部堆。 */
    if (atomic_flag_test_and_set(&s_diag_dumping)) {
        return;
    }
    audio_receiver_get_timing_info(&ti);
    audio_output_get_diag(&od, true);
    audio_receiver_get_stats(&st);
    ptp_clock_get_stats(&ps);

    ESP_LOGI("audioq",
             "underrun=+%u timeout=+%u lowbuf=+%u max_block_us=%u max_loop_gap_us=%u "
             "werr=+%u(0x%x) zero=+%u buf=%ums/%dpk late=+%u gaps=+%u | "
             "codec=%s sr=%d stream=%d "
             "anchor=%d playout=%d ptp=%d off=%lldus clock_gap=%lldus "
             "act=%d read=+%u wrote=+%u total=%u rx=+%u dec=+%u drop=+%u decerr=+%u",
             (unsigned)diag_delta(od.underruns, prev_od.underruns),
             (unsigned)diag_delta(od.write_timeouts, prev_od.write_timeouts),
             (unsigned)diag_delta(od.low_buffer_events, prev_od.low_buffer_events),
             (unsigned)od.max_write_block_us, (unsigned)od.max_loop_gap_us,
             (unsigned)diag_delta(od.write_errors, prev_od.write_errors),
             (unsigned)od.last_err,
             (unsigned)diag_delta(od.zero_reads, prev_od.zero_reads),
             (unsigned)ti.buffered_ms, ti.buffered_frames,
             (unsigned)diag_delta(ti.late_drops, prev_ti.late_drops),
             (unsigned)diag_delta(ti.gaps, prev_ti.gaps),
             ti.codec, ti.sample_rate, ti.stream_type,
             (int)ti.anchor_valid, (int)ti.playout_started, (int)ti.ptp_locked,
             (long long)(ps.filtered_offset_ns / 1000LL),
             (long long)((ps.last_offset_ns - ps.filtered_offset_ns) / 1000LL),
             (int)od.active,
             (unsigned)diag_delta(od.frames_read, prev_od.frames_read),
             (unsigned)diag_delta(od.bytes_written, prev_od.bytes_written),
             (unsigned)od.total_frames,
             (unsigned)diag_delta(st.packets_received, prev_st.packets_received),
             (unsigned)diag_delta(st.packets_decoded, prev_st.packets_decoded),
             (unsigned)diag_delta(st.packets_dropped, prev_st.packets_dropped),
             (unsigned)diag_delta(st.decrypt_errors, prev_st.decrypt_errors));
    prev_od = od;
    prev_ti = ti;
    prev_st = st;
    atomic_flag_clear(&s_diag_dumping);
}

/*---------------- 会话任务：切采样率这类慢动作放这里，别阻塞 RTSP 任务 ----------------*/

/* 会话余量探针：四个连接期任务栈与实际代码一样显式放 PSRAM，
 * TCB 仍占内部 RAM；这里验证服务就绪后能完整建立 4/4。 */
static void headroom_probe_task(void *arg)
{
    (void)arg;
    vTaskSuspend(NULL);   /* 由调用者删除 */
}

/* 分段内存日志：定位内部 RAM 被谁吃掉（只打印，不分配） */
static void log_mem_step(const char *step)
{
    ESP_LOGI(TAG, "[mem] %-16s internal=%u B (largest %u B) PSRAM=%u B (largest %u B)", step,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
}

/* 与各任务实际栈保持一致（rtsp_client / event_port / audio_recv / ctrl_recv）：
 * 会话建立时这 4 个任务会依次创建，这里同时建 4 个同尺寸空任务来"预演"一次，
 * 直接回答"AM 连接时还能不能建起来"。 */
#define PROBE_RTSP_STACK   8192
#define PROBE_EVENT_STACK  3072
#define PROBE_RECV_STACK   12288
#define PROBE_CTRL_STACK   3072

void airplay_esp32_log_headroom(const char *when)
{
    uint32_t free_before = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    uint32_t largest_before =
        (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);

    const char *names[4] = {"p_rtsp", "p_event", "p_recv", "p_ctrl"};
    const uint32_t stacks[4] = {PROBE_RTSP_STACK, PROBE_EVENT_STACK,
                                PROBE_RECV_STACK, PROBE_CTRL_STACK};
    TaskHandle_t h[4] = {NULL};
    int ok = 0;
    for (int i = 0; i < 4; i++) {
        if (xTaskCreatePinnedToCoreWithCaps(
                headroom_probe_task, names[i], stacks[i], NULL, 1, &h[i],
                AIRPLAY_AUDIO_CORE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS &&
            h[i] != NULL) {
            ok++;
        }
    }

    uint32_t free_after = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    uint32_t largest_after =
        (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);

    for (int i = 0; i < 4; i++) {
        if (h[i]) {
            vTaskDeleteWithCaps(h[i]);
        }
    }

    ESP_LOGI(TAG,
             "[%s] internal=%u B (largest %u) | PSRAM栈会话模拟 8K+3K+12K+3K 任务: %d/4 建成, "
             "建后 free=%u B (largest %u)",
             when, (unsigned)free_before, (unsigned)largest_before, ok,
             (unsigned)free_after, (unsigned)largest_after);
}

static esp_err_t session_audio_end(void)
{
    /* main 的 audio_end 会在同一仲裁锁内完成停写和 codec/PA 切换。 */
    if (s_cfg.audio_end) return s_cfg.audio_end();
    return audio_output_set_active(false);
}

static void session_task(void *arg)
{
    (void)arg;
    session_cmd_t cmd;
    for (;;) {
        TickType_t wait = s_stop_retry_pending ? pdMS_TO_TICKS(100) : portMAX_DELAY;
        if (xQueueReceive(s_session_q, &cmd, wait) != pdTRUE) {
            if (!s_stop_retry_pending) continue;
            cmd = SESSION_CMD_RETRY_END;
        }

        if (cmd == SESSION_CMD_BEGIN) {
            /* 上一轮停写若尚未确认，先完成清场，绝不在旧写任务上重开 44.1k。 */
            if (s_stop_retry_pending) {
                esp_err_t stop_err = session_audio_end();
                if (stop_err != ESP_OK) {
                    ESP_LOGW(TAG, "上轮停写仍未确认，推迟本轮激活：%s", esp_err_to_name(stop_err));
                    continue;
                }
                s_stop_retry_pending = false;
            }

            log_mem_step("session begin");
            esp_err_t output_err = s_cfg.audio_begin ? s_cfg.audio_begin()
                                                     : audio_output_set_active(true);
            if (output_err != ESP_OK) {
                /* 失败即中止激活；回调负责保持 PA off，并恢复本机输出参数。 */
                ESP_LOGE(TAG, "audio_begin/播放激活失败：%s", esp_err_to_name(output_err));
                esp_err_t stop_err = session_audio_end();
                s_stop_retry_pending = stop_err != ESP_OK;
                if (s_cfg.on_event) s_cfg.on_event(AIRPLAY_EVT_SESSION_END, 0, 0, NULL);
                continue;
            }
            ESP_LOGI(TAG, "AirPlay 会话开始（I2S 44.1kHz，播放任务已激活）");
            airplay_esp32_dump_diag();
            if (s_cfg.on_event) s_cfg.on_event(AIRPLAY_EVT_SESSION_BEGIN, 0, 0, NULL);
        } else {
            if (cmd == SESSION_CMD_END) {
                /* 在计数器清零和 DMA 清场前留下本会话最终汇总。 */
                airplay_esp32_dump_diag();
            }
            esp_err_t output_err = session_audio_end();
            if (output_err != ESP_OK) {
                /* 待办不随队列 reset 丢失：每 100ms 重试停写、DMA/flush/cursor 和 codec 清场。 */
                s_stop_retry_pending = true;
                ESP_LOGW(TAG, "停写未确认，100ms 后重试完整清场：%s",
                         esp_err_to_name(output_err));
            } else {
                s_stop_retry_pending = false;
                ESP_LOGI(TAG, "AirPlay 会话输出已收回本机（I2S 16kHz）");
            }
            if (cmd == SESSION_CMD_END) {
                /* END 事件只投一次；RETRY 仅做后台清场，不重复刷 UI。 */
                if (s_cfg.on_event) s_cfg.on_event(AIRPLAY_EVT_SESSION_END, 0, 0, NULL);
            }
        }
    }
}

static void session_begin(const char *why)
{
    if (s_session_active || s_session_q == NULL) return;
    s_session_active = true;
    s_session_start_us = esp_timer_get_time();
    s_last_diag_us = s_session_start_us;
    s_last_packet_us = s_session_start_us;
    /* 队列里可能残留上一轮 END：清掉再排 BEGIN */
    xQueueReset(s_session_q);
    session_cmd_t cmd = SESSION_CMD_BEGIN;
    xQueueSend(s_session_q, &cmd, 0);
    ESP_LOGI(TAG, "会话触发（%s）", why);
}

static void session_end(const char *why)
{
    if (!s_session_active || s_session_q == NULL) return;
    s_session_active = false;
    xQueueReset(s_session_q);
    session_cmd_t cmd = SESSION_CMD_END;
    xQueueSend(s_session_q, &cmd, 0);
    artwork_clear();
    ESP_LOGI(TAG, "会话结束触发（%s）", why);
}

/*---------------- rtsp_events 观察者 ----------------*/

static void on_rtsp_event(rtsp_event_t event, const rtsp_event_data_t *data,
                          void *user_data)
{
    (void)user_data;

    switch (event) {
    case RTSP_EVENT_CLIENT_CONNECTED:
        s_rtsp_connected = true;
        ESP_LOGI(TAG, "AirPlay 客户端接入（事件通道）");
        session_begin("客户端接入");
        break;

    case RTSP_EVENT_PLAYING:
        if (!s_session_active) {
            session_begin("RTSP PLAYING");
        } else if (s_cfg.on_event) {
            s_cfg.on_event(AIRPLAY_EVT_PLAYING, 1, 0, NULL);
        }
        break;

    case RTSP_EVENT_PAUSED:
        if (s_session_active && s_cfg.on_event) {
            s_cfg.on_event(AIRPLAY_EVT_PAUSED, 0, 0, NULL);
        }
        break;

    case RTSP_EVENT_DISCONNECTED:
        s_rtsp_connected = false;
        session_end("RTSP 断开");
        break;

    case RTSP_EVENT_METADATA: {
        if (data == NULL) break;
        const rtsp_metadata_t *m = &data->metadata;

        /* 曲名/艺术家 → 音乐页曲名 */
        if (s_cfg.on_event && (m->title[0] || m->artist[0])) {
            char text[96] = {0};
            if (m->title[0] && m->artist[0]) {
                snprintf(text, sizeof(text), "%s - %s", m->title, m->artist);
            } else {
                snprintf(text, sizeof(text), "%s", m->title[0] ? m->title : m->artist);
            }
            ESP_LOGI(TAG, "元数据：%s", text);
            s_cfg.on_event(AIRPLAY_EVT_METADATA, 0, 0, text);
        }

        /* 进度：位置/时长（秒） */
        if (s_cfg.on_event && (m->duration_secs > 0 || m->position_secs > 0)) {
            ESP_LOGI(TAG, "进度：%u / %u s", (unsigned)m->position_secs,
                     (unsigned)m->duration_secs);
            s_cfg.on_event(AIRPLAY_EVT_PROGRESS, (int)m->position_secs,
                           (int)m->duration_secs, NULL);
        }

        /* 封面：复制到组件 PSRAM 缓冲后通知（原始 JPEG/PNG 字节） */
        if (m->artwork_data && m->artwork_len > 0) {
            if (artwork_store(m->artwork_data, m->artwork_len) == ESP_OK) {
                size_t len = 0;
                uint32_t ver = 0;
                artwork_get(&len, &ver);
                if (ver != s_last_artwork_version) {
                    s_last_artwork_version = ver;
                    ESP_LOGI(TAG, "封面就绪：%zu B（version %u），通知主工程解码",
                             len, (unsigned)ver);
                    if (s_cfg.on_event) {
                        s_cfg.on_event(AIRPLAY_EVT_ARTWORK, (int)len, (int)ver, NULL);
                    }
                }
            }
        }
        break;
    }

    default:
        break;
    }
}

/*---------------- 看门狗 + 诊断任务 ----------------*/

static void monitor_task(void *arg)
{
    (void)arg;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(200));
        if (!s_running) continue;

        audio_stats_t st;
        audio_receiver_get_stats(&st);
        int64_t now = esp_timer_get_time();

        if (st.packets_received != s_last_packets) {
            s_last_packets = st.packets_received;
            s_last_packet_us = now;
            if (!s_session_active) {
                session_begin("收到音频包");
            }
        }

        /* 兜底结束：没有 RTSP 连接且 60s 没有任何音频包（暂停不算，暂停时仍连着） */
        if (s_session_active && !s_rtsp_connected &&
            s_last_packet_us != 0 &&
            (now - s_last_packet_us) > 60LL * 1000000LL) {
            session_end("60s 无音频");
        }

        /* 会话中每分钟一行汇总，避免诊断日志本身干扰播放。 */
        if (s_session_active && (now - s_last_diag_us) > 60000000LL) {
            s_last_diag_us = now;
            airplay_esp32_dump_diag();
        }
    }
}

/*---------------- 对外的三个入口 ----------------*/

esp_err_t airplay_esp32_init(const airplay_config_t *cfg)
{
    if (cfg == NULL || cfg->i2s_tx_handle == NULL) {
        ESP_LOGE(TAG, "airplay_esp32_init：缺少 I2S TX 句柄");
        return ESP_ERR_INVALID_ARG;
    }
    if (s_inited) {
        return ESP_OK;
    }

    s_cfg = *cfg;
    s_session_q = xQueueCreate(4, sizeof(session_cmd_t));
    if (s_session_q == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = settings_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "settings_init 失败：%s", esp_err_to_name(err));
        return err;
    }
    err = playback_control_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "playback_control_init 失败：%s", esp_err_to_name(err));
        return err;
    }
    led_init();   /* 本板无状态灯带，垫片为空实现 */
    rtsp_events_register(on_rtsp_event, NULL);

    /* 栈深度按真机高水位+余量设定：sess 走会话生命周期+codec重配+日志，链最深。
     * 这两个任务只做 I2C/codec/统计/日志，不访问 NVS/Flash，栈放 PSRAM 节省
     * 10KB 内部 RAM；分配失败回退内部 RAM，仍失败则 AirPlay 整体降级不重启。 */
    TaskHandle_t sess_h = NULL, mon_h = NULL;
    if (xTaskCreatePinnedToCoreWithCaps(
            session_task, "airplay_sess", 6144, NULL, 5, &sess_h,
            AIRPLAY_AUDIO_CORE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(
                session_task, "airplay_sess", 6144, NULL, 5, &sess_h,
                AIRPLAY_AUDIO_CORE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGE(TAG, "airplay_sess 任务创建失败（AirPlay 降级不可用）");
            return ESP_ERR_NO_MEM;
        }
        ESP_LOGW(TAG, "airplay_sess PSRAM 栈失败，已回退内部 RAM");
    }
    if (xTaskCreatePinnedToCoreWithCaps(
            monitor_task, "airplay_mon", 4096, NULL, 4, &mon_h,
            AIRPLAY_AUDIO_CORE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(
                monitor_task, "airplay_mon", 4096, NULL, 4, &mon_h,
                AIRPLAY_AUDIO_CORE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGE(TAG, "airplay_mon 任务创建失败（AirPlay 降级不可用）");
            if (sess_h) vTaskDeleteWithCaps(sess_h);
            return ESP_ERR_NO_MEM;
        }
        ESP_LOGW(TAG, "airplay_mon PSRAM 栈失败，已回退内部 RAM");
    }
    ESP_LOGI("tasks", "airplay_sess: core=%d prio=5 stack=PSRAM+fallback", AIRPLAY_AUDIO_CORE);
    ESP_LOGI("tasks", "airplay_mon: core=%d prio=4 stack=PSRAM+fallback", AIRPLAY_AUDIO_CORE);

    s_inited = true;
    ESP_LOGI(TAG, "AirPlay 组件已初始化（设备名走 settings/NVS）");
    return ESP_OK;
}

esp_err_t airplay_esp32_start(void)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_running) {
        return ESP_OK;
    }

    log_mem_step("airplay_start");
    esp_err_t err = ptp_clock_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "PTP 时钟初始化失败：%s", esp_err_to_name(err));
        return err;
    }
    log_mem_step("ptp");
    err = hap_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "hap_init 失败：%s", esp_err_to_name(err));
        return err;
    }
    log_mem_step("hap");
    err = audio_receiver_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "audio_receiver_init 失败：%s", esp_err_to_name(err));
        return err;
    }
    log_mem_step("receiver_init");
    err = audio_output_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "audio_output_init 失败：%s", esp_err_to_name(err));
        return err;
    }
    log_mem_step("output_init");
    /* 播放任务常驻创建（空闲不写 DMA）：保证音频一到就能立刻出声，
     * 不再依赖"会话事件先于音频到达"的时序。 */
    err = audio_output_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "audio_output_start 失败：%s", esp_err_to_name(err));
        return err;
    }
    log_mem_step("output_task");
    err = mdns_airplay_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_airplay_init 失败：%s", esp_err_to_name(err));
        return err;
    }
    log_mem_step("mdns");
    err = rtsp_server_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rtsp_server_start 失败：%s", esp_err_to_name(err));
        return err;
    }
    log_mem_step("rtsp");

    playback_control_set_source(PLAYBACK_SOURCE_AIRPLAY);
    s_running = true;
    airplay_esp32_log_headroom("service ready");
    ESP_LOGI(TAG, "AirPlay 服务就绪（RTSP :7000 + mDNS 广播）");
    return ESP_OK;
}

void airplay_esp32_stop(void)
{
    if (!s_running) return;
    if (s_session_active) {
        session_end("服务停止");
    }
    rtsp_server_stop();
    s_running = false;
    playback_control_set_source(PLAYBACK_SOURCE_NONE);
    ESP_LOGI(TAG, "AirPlay 服务已停止");
}

bool airplay_esp32_is_running(void)
{
    return s_running;
}

bool airplay_esp32_session_active(void)
{
    return s_session_active;
}

static esp_err_t output_active_arbitrated(bool active, bool full_flush)
{
    if (!s_session_active && active) return ESP_ERR_INVALID_STATE;
    esp_err_t ret = active ? audio_output_set_active(true)
                           : (full_flush ? audio_output_set_active(false)
                                         : audio_output_pause());
    if (!active) {
        s_stop_retry_pending = ret != ESP_OK;
        if (ret != ESP_OK && s_session_q) {
            session_cmd_t retry = SESSION_CMD_RETRY_END;
            xQueueSend(s_session_q, &retry, 0); /* 队列满时 100ms 超时仍会重试 */
        }
    }
    return ret;
}

esp_err_t airplay_esp32_set_output_active(bool active)
{
    /* 告警暂停保留锚点；真正的会话结束走下面的完整清场入口。 */
    return output_active_arbitrated(active, false);
}

esp_err_t airplay_esp32_set_session_output_active(bool active)
{
    return output_active_arbitrated(active, true);
}

/*---------------- 会话期远程控制（DACP） ----------------*/

static void remote_dacp_warn(const char *what)
{
    if (!dacp_is_active()) {
        ESP_LOGW(TAG, "%s：DACP 不可用（AirPlay 2 客户端通常不带 DACP 头），"
                 "命令只在本机排队，手机端可能无响应", what);
    }
}

bool airplay_esp32_remote_next(void)
{
    if (!s_session_active) return false;
    playback_control_next();
    remote_dacp_warn("next");
    return true;
}

bool airplay_esp32_remote_prev(void)
{
    if (!s_session_active) return false;
    playback_control_prev();
    remote_dacp_warn("prev");
    return true;
}

bool airplay_esp32_remote_play_pause(void)
{
    if (!s_session_active) return false;
    bool dacp = dacp_is_active();
    playback_control_play_pause();   /* DACP 可用走远程；不可用退化为本机静音并回发 PLAYING/PAUSED */
    if (!dacp) {
        ESP_LOGW(TAG, "play/pause：DACP 不可用，执行本机静音回退");
    }
    return dacp;
}

int airplay_esp32_volume_percent(void)
{
    /* AirPlay 侧音量：0 dB = 满，-30 dB 及以下 = 静音，按 dB 线性映射成百分比 */
    int32_t q15 = airplay_get_volume_q15();
    if (q15 <= 0) return 0;
    if (q15 >= 32768) return 100;
    float db = 20.0f * log10f((float)q15 / 32768.0f);
    if (db <= -30.0f) return 0;
    return (int)((db + 30.0f) / 30.0f * 100.0f + 0.5f);
}
