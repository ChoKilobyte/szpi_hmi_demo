#pragma once

/*
 * audio_out —— 音频输出仲裁（I2S1 TX 只有一个，谁用谁排队）
 *
 * 本板 ES8311（播放）与 ES7210（录音）共用 I2S1 的 MCLK/BCK/WS，BSP 建了一对
 * 全双工 TX/RX。AirPlay 也要往同一个 ES8311 写 44.1kHz 的 PCM，而同一 I2S 端口
 * 只能有一个 TX channel，所以：
 *
 *   - TX 句柄始终归 BSP；AirPlay 借用它（不新建通道）；
 *   - 提示音（tone_gen）与 AirPlay 播放共用一个互斥锁；
 *   - AirPlay 会话期间提示音直接丢弃（闪避），会话结束后恢复；
 *   - 采样率只在会话边界切换：44.1kHz（AirPlay）↔ 16kHz（本机提示音），
 *     切换时先关录音口（全双工共享时钟，ES7210 会被一起带跑）。
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t audio_out_init(void);

/* AirPlay 会话是否占用着输出 */
bool audio_out_airplay_active(void);
/* AirPlay 停写是否仍未确认（pending 重试中）：此时不得重新 begin 激活 44.1kHz */
bool audio_out_airplay_stop_pending(void);

/* 会话边界（由 AirPlay 组件的会话任务调用）：切采样率 + 关/开录音口 + 功放 */
esp_err_t audio_out_airplay_begin(void);
esp_err_t audio_out_airplay_end(void);
esp_err_t audio_out_airplay_pause(void);

/* 本机硬件音量（ES8311 寄存器）单一数据源：0..100 */
void audio_out_set_hw_volume(int vol);

/* 告警期间强制最大音量，逻辑音量保持不变，解除后恢复 */
void audio_out_set_alert_override(bool enabled);

/* 提示音写入（AirPlay 活跃时返回 ESP_ERR_INVALID_STATE，调用方应放弃本次提示音） */
esp_err_t audio_out_write_tone(const void *buf, size_t len, size_t *written, uint32_t timeout_ms);

/*---------------- 语音 VOICE 所有者（《架构_语音AI链路》§6） ----------------*/
/* 语音会话取得输出：要求 AirPlay 已停写且无告警，配置本机 16kHz、关 PA/麦克风。 */
esp_err_t audio_out_voice_acquire(void);
/* 语音是否仍持有输出（用于提示音任务/PA 保护）。 */
bool audio_out_voice_active(void);
/* 语音 TTS 是否正在占用输出（提示音必须让路）。 */
bool audio_out_voice_tts_active(void);
/* 开/关 16kHz 四通道录音口（仅 VOICE 持有期间）。 */
esp_err_t audio_out_voice_mic_enable(bool enable);
/* 唤醒词后台监听：仅在无 AirPlay/VOICE/告警且非停写 pending 时开/关 16kHz 录音口；
 * 读取与 audio_out 状态检查同锁，关麦/切频不会插到一次读数中间。 */
esp_err_t audio_out_wake_mic_set_active(bool active);
esp_err_t audio_out_wake_mic_read(int16_t *raw4ch, int len_bytes);
/* 按实际 TTS PCM 格式配置 ES8311 + I2S TX，并开 PA（仅 VOICE 持有期间）。 */
esp_err_t audio_out_voice_prepare_play(uint32_t sample_rate, uint32_t bits,
                                       uint8_t channels);
/* 有界写入立体声 PCM（仅 VOICE 持有且无 AirPlay/告警）。 */
esp_err_t audio_out_voice_write(const void *buf, size_t len, size_t *written,
                                uint32_t timeout_ms);
/* 释放 VOICE：恢复本机 16kHz 并关 PA；AirPlay 恢复由调用方按会话存在性决定。 */
void audio_out_voice_release(void);
/* 告警/熄屏等紧急中止：立即撤销 VOICE 并关麦，不覆盖告警 PA 状态。 */
void audio_out_voice_abort(void);

/* 自检：按会话开始的真实顺序跑一遍「关麦 → 44.1k → 16k → 开麦」并打印每步结果，
 * 用于确认 ES8311/I2S 在 44.1kHz 下能正常重配（Kconfig HMI_AUDIO_SELFTEST）。 */
esp_err_t audio_out_selftest(void);

#ifdef __cplusplus
}
#endif
