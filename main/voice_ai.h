#pragma once

/*
 * voice_ai —— 端到端语音 AI 链路（《架构_语音AI链路》DSH-10～19）
 *
 * 链路：PTT → 四麦 raw 采集/选麦/DC/限幅/VAD/RMS → 60ms Opus/BP3 →
 *       WS /ws + hello → 队列排空后 stt_end → MQTT home/agent/reply →
 *       HTTP GET /tts/ 有界下载 → WAV RIFF 校验/simple decoder →
 *       audio_out VOICE 所有权 → I2S 播放 → 恢复 AirPlay/IDLE。
 *
 * 约束：
 *   - 不做唤醒词/波束成形/AEC/HTTP STT；上传固定 WS，TTS 首版只收 WAV PCM16。
 *   - 网络/MQTT 回调只投事件；LVGL 仍只在 Core0 主线程任务里更新。
 *   - 录音/上传/下载/解码/播放全部经 audio_out 仲裁；不新建 I2S 通道。
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 语音会话 → mainTask 的 UI 事件（经 INTENT_VOICE_EVT 投递，带本地代际） */
typedef enum {
    VOICE_UI_STATE = 1,   /* payload = ui_state_t */
    VOICE_UI_SUBTITLE,    /* payload = 保留毫秒，text = 回复文本（UTF-8 安全截断） */
    VOICE_UI_TOAST,       /* text = 短提示 */
    VOICE_UI_FAILED,      /* text = 失败原因（压暗宠物 + Toast） */
    VOICE_UI_RIPPLE,      /* 唤醒绿色涟漪 */
} voice_ui_evt_t;

/* 启动语音任务与固定缓冲（host 为空时仍可启动，PTT 会明确提示禁用）。 */
bool voice_ai_start(void);

/* mainTask 路由入口（非阻塞投命令）。 */
void voice_ai_ptt(void);
/* 供常驻唤醒任务判断互斥：非 IDLE（录音/思考/下载/说话/准备）或持有音频输出时为 false。 */
bool voice_ai_is_idle(void);
/* 当前生效的录音/唤醒主麦 raw slot（配置固定槽或自动探测选定槽）。 */
int voice_ai_mic_slot_get(void);
/* 自动选麦模式下由唤醒监听回报探测到的主麦槽位。 */
void voice_ai_set_auto_mic_slot(int slot);
/* 唤醒看门狗兜底：请求正在进行的语音会话立即取消并收敛回 IDLE。 */
void voice_ai_force_cancel_busy(const char *reason);
/* main.c 维护的 AirPlay 播放状态（false = 无会话或暂停/空闲，会话可仍在）。 */
bool app_music_is_playing(void);
void voice_ai_on_net(bool up);
void voice_ai_on_mqtt(bool up);
void voice_ai_alert_begin(void);
void voice_ai_alert_end(void);
void voice_ai_on_flip(bool down);

/* mijia_service MQTT 回调入口：有界复制 text/tts_url 后投队列，不做 HTTP/LVGL/I2S。 */
void voice_ai_on_reply(const char *user, const char *text, const char *tts_url);

/* MQTT 解析侧 URL 白名单校验：仅 http://<HMI_CHOBIST_HOST>:<HMI_HTTP_PORT>/tts/... */
bool voice_ai_tts_url_valid(const char *url);

#ifdef __cplusplus
}
#endif
