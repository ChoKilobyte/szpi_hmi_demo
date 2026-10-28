#pragma once

/*
 * airplay_esp32 —— 完整 AirPlay 2 接收器（移植自 rbouteiller/airplay-esp32 v0.2.1）
 *
 * 依赖方向：main → 本组件。组件不反向依赖 main，硬件相关的东西由 main 通过
 * airplay_config_t 注入（I2S TX 句柄 + 会话开始/结束钩子 + 事件回调），
 * 这样既守住了「同一 I2S 端口只能有一个 TX」的仲裁方案，也让本组件保持独立。
 */

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* BSP 建 TX/RX 时使用同一组参数；时序引擎也按这两个数计算输出管线延迟。
 * 6×384 在 44.1kHz 下约 52.2ms；TX+RX 合计比旧 6×240 多 6912B，
 * 不再采用会让内部 DMA 一次多占 13056B 的 8×384。 */
#define AIRPLAY_I2S_DMA_DESC_NUM   6
#define AIRPLAY_I2S_DMA_FRAME_NUM  384

/* AirPlay 会话/播放事件（组件 → main，main 转成意图总线） */
typedef enum {
    AIRPLAY_EVT_SESSION_BEGIN = 0,  // 会话开始（音频即将/已经流动）
    AIRPLAY_EVT_SESSION_END,        // TEARDOWN / 连接断开 / 长时间无音频
    AIRPLAY_EVT_PLAYING,            // 从暂停恢复
    AIRPLAY_EVT_PAUSED,             // 暂停（会话仍在）
    AIRPLAY_EVT_METADATA,           // text = "曲名 - 艺术家"
    AIRPLAY_EVT_PROGRESS,           // value = 播放位置(s)，value2 = 总时长(s)
    AIRPLAY_EVT_ARTWORK,            // value = 封面字节数，value2 = 版本号
} airplay_evt_t;

/* value2 让进度（位置/时长）与封面（长度/版本）各带两个整数，不必塞进字符串 */
typedef void (*airplay_evt_cb_t)(airplay_evt_t evt, int value, int value2,
                                 const char *text);

typedef struct {
    /* BSP 的 I2S TX 句柄（i2s_chan_handle_t）——AirPlay 直接写它，
     * 不再自建 I2S 通道（同一端口只能有一个 TX channel）。 */
    void *i2s_tx_handle;

    /* 会话开始：在 main 仲裁锁内切 44.1kHz、停提示音并激活 playback；失败则保持静默 */
    esp_err_t (*audio_begin)(void);
    /* 会话结束：在同一仲裁锁内停写清场、切回 16kHz；告警时保持 PA 开启 */
    esp_err_t (*audio_end)(void);
    /* 清 DMA 前临时 mute codec，避免从任意波形位置硬切产生爆音 */
    esp_err_t (*audio_mute)(bool mute);

    /* 事件回调（在组件内部任务上下文中调用，不要在里面长阻塞） */
    airplay_evt_cb_t on_event;
} airplay_config_t;

/* 保存配置并初始化 settings/HAP/播放控制等基础设施（网络未就绪时也可调用） */
esp_err_t airplay_esp32_init(const airplay_config_t *cfg);

/* 拿到 IP 后调用：启动 PTP/hap/audio_receiver/audio_output(握手)/mDNS/RTSP 服务 */
esp_err_t airplay_esp32_start(void);

/* 停服务（掉线时调用；重连后可再次 start） */
void airplay_esp32_stop(void);

bool airplay_esp32_is_running(void);

/* 会话是否进行中（RTSP 客户端已接入、尚未断开）。
 * 远程控制只在会话期有效；无会话时调用方应走本地演示路径。 */
bool airplay_esp32_session_active(void);

/* 临时让出/恢复 PCM 输出，不结束 RTSP 会话（本机安全告警独占 I2S 时使用）。 */
esp_err_t airplay_esp32_set_output_active(bool active);
/* 真正会话边界：false 时完整清接收缓冲/锚点；供 audio_out 仲裁事务调用。 */
esp_err_t airplay_esp32_set_session_output_active(bool active);

/* 会话期远程控制（DACP）：next/prev/play-pause。
 * - next/prev：返回 true = 会话进行中（已按远程路径处理）；false = 无会话，调用方走本地演示。
 * - play_pause：返回 true = DACP 可用且已发 playpause；false = 无会话，或 DACP 不可用
 *   （此时组件已退化为本机静音，并会回发 PLAYING/PAUSED，调用方只需提示，不要重复翻转）。
 * DACP 不可用（AirPlay 2 客户端未提供 DACP-ID/Active-Remote）时命令无法到达手机，
 * next/prev 仍返回 true（会话语义），组件会打 warning 日志。 */
bool airplay_esp32_remote_next(void);
bool airplay_esp32_remote_prev(void);
bool airplay_esp32_remote_play_pause(void);

/* 远端（iPhone）当前音量百分比 0..100，未设置过返回 -1 */
int airplay_esp32_volume_percent(void);

/* 本机音量百分比 0..100；会话播放时与远端 Q15 增益相乘，不影响空闲默认值。 */
void airplay_esp32_set_local_volume(int percent);

/* 组件内部使用（audio_output.c 取共享的 I2S TX 句柄） */
void *airplay_get_i2s_tx_handle(void);
esp_err_t airplay_esp32_set_output_mute(bool mute);

/* 取最近一张封面（原始 JPEG/PNG 字节）到调用方缓冲。
 * 返回拷到的字节数，0 = 没有可用封面/缓冲太小。 */
size_t airplay_esp32_copy_artwork(uint8_t *dst, size_t cap);

/* 诊断：把当前会话的同步/缓冲状态打进一行日志（组件内部每秒自动调用） */
void airplay_esp32_dump_diag(void);

/* 诊断：按实际 PSRAM 栈配置预演四个会话任务，打印 4/4 与内部 RAM 余量 */
void airplay_esp32_log_headroom(const char *when);

#ifdef __cplusplus
}
#endif
