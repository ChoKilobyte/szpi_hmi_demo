#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "freertos/FreeRTOS.h"

/**
 * Priority of the playback task in every output backend.
 *
 * It MUST outrank every audio source task (realtime UDP receiver = 8,
 * control receiver = 7, buffered TCP reader = 5) because the source tasks
 * are pinned to the same core.  A source task that outranks playback starves
 * it during a receive burst; the DMA ring (~46 ms) then runs dry and
 * auto_clear emits silence, so wall-clock advances while no audio is
 * consumed and the playout position slips permanently late.  That was the
 * mechanism behind the realtime-stream drift in issue #122 — the buffered
 * path was unaffected only because its reader task sits at priority 5.
 *
 * Playback cannot starve the sources in return: it blocks on the DMA write
 * for all but a few hundred microseconds of each ~8 ms frame period.
 */
#define AUDIO_PLAYBACK_TASK_PRIORITY 9

/**
 * Anti-click ramp around a receiver underrun, in microseconds.
 *
 * A hard cut from an arbitrary waveform sample to zero (and back) is a step
 * edge, audible as a click.  Entering an underrun emits a ~3 ms ramp from the
 * last delivered sample down to zero; the first real block after recovery is
 * ramped back up over the same span.  3 ms at 44.1 kHz is 132 samples: long
 * enough to remove the edge, short enough to read as a mute rather than a
 * fade.
 */
#define AUDIO_FADE_US 3000

/**
 * I2S writer timeout and retry budget.
 *
 * i2s_channel_write() returns ESP_ERR_TIMEOUT with a partial byte count when
 * the DMA ring stays full for the whole timeout.  Dropping the unwritten tail
 * truncates the block mid-waveform, which is itself a click, so the writer
 * retries the remainder instead of discarding it.  Two retries bound the
 * worst case at ~300 ms; that is already a pathological DMA stall, but
 * finishing the block still beats a guaranteed truncation click.
 */
#define AUDIO_WRITE_TIMEOUT_MS 100
#define AUDIO_WRITE_RETRIES 2

/**
 * Output channel mode. LEFT/RIGHT route the chosen source channel to both
 * speakers; MONO plays the (L+R)/2 downmix on both speakers; STEREO (default)
 * plays the normal left/right mix.
 */
typedef enum {
  AUDIO_CHANNEL_STEREO = 0,
  AUDIO_CHANNEL_LEFT,
  AUDIO_CHANNEL_RIGHT,
  AUDIO_CHANNEL_MONO,
} audio_channel_mode_t;

/**
 * Initialize the audio output backend (I2S / SPDIF / USB UAC).
 */
esp_err_t audio_output_init(void);

/**
 * Start the audio playback task.
 */
void audio_output_start(void);

/**
 * Flush output buffers (clears stale audio on pause/seek).
 */
void audio_output_flush(void);

/* 会话门控：AirPlay 会话进行中才允许写 DMA（空闲期把 TX 让给本机提示音）。
 * 播放任务在服务启动时就创建好，靠这个开关起停，避免"任务未就绪"的时序问题。 */
esp_err_t audio_output_set_active(bool active);

/* 告警临时暂停：停写并清 DMA/重采样状态，但保留接收缓冲和时序锚点。
 * 恢复后由时序层丢弃过期帧；会话结束仍用 set_active(false) 完整清场。 */
esp_err_t audio_output_pause(void);
bool audio_output_is_active(void);

/* 诊断快照（会话累计计数），用于串口定位爆音/没声音 */
typedef struct {
  uint32_t frames_read;     /* 累计从抖动缓冲读到的帧 */
  uint32_t bytes_written;   /* 累计成功写入 I2S 的字节 */
  uint32_t zero_reads;      /* 累计缓冲空（输出静音）次数 */
  uint32_t write_errors;    /* 累计 i2s_channel_write 失败次数 */
  uint32_t write_timeouts;  /* 累计 I2S 写超时（含静音写）次数 */
  uint32_t low_buffer_events; /* receiver buffer 低水位进入次数 */
  uint32_t max_write_block_us; /* 播放任务单次 I2S 写最长阻塞时间 */
  uint32_t max_loop_gap_us;   /* 相邻两次 DMA 写入口的最大间隔 */
  uint32_t last_err;        /* 最近一次写错误码 */
  uint32_t total_frames;    /* 本次会话累计写入帧 */
  uint32_t underruns;       /* 累计 DMA underrun */
  bool active;              /* 会话是否在进行 */
} audio_output_diag_t;
/* reset_peaks=true 时快照后清零两个峰值，供“本分钟最大值”统计。 */
void audio_output_get_diag(audio_output_diag_t *out, bool reset_peaks);

/**
 * Stop the AirPlay playback task (for yielding I2S to another source)
 */
void audio_output_stop(void);

/**
 * Write raw PCM data to the I2S output.
 * Can be used by any audio source (BT A2DP, etc.) when the AirPlay
 * playback task is stopped.
 *
 * @param data   PCM data buffer (interleaved stereo, 16-bit)
 * @param bytes  Number of bytes to write
 * @param wait   Maximum ticks to wait for I2S DMA space
 * @return ESP_OK on success
 */
esp_err_t audio_output_write(const void *data, size_t bytes, TickType_t wait);

/**
 * Change the I2S sample rate (e.g. when BT negotiates 48 kHz)
 *
 * @param rate  Sample rate in Hz (e.g. 44100, 48000)
 */
void audio_output_set_sample_rate(uint32_t rate);

/**
 * Notify the output of the source sample rate (from AirPlay ANNOUNCE).
 * The resampler is re-initialized if the rate changes.
 */
void audio_output_set_source_rate(int rate);

/**
 * Return the I2S DMA pipeline latency in microseconds.
 *
 * This is computed from the DMA descriptor count and frame count
 * (both set at init time) divided by the output sample rate — i.e.
 *   (dma_desc_num × dma_frame_num × 1 000 000) / sample_rate
 *
 * Using this value instead of a hard-coded constant means the latency
 * stays correct if the DMA config or sample rate is ever changed.
 */
uint32_t audio_output_get_hardware_latency_us(void);

/**
 * Sample the live output pipeline delay: how long from now until the first
 * sample of the NEXT backend write is heard.
 *
 * Unlike audio_output_get_hardware_latency_us(), which models a permanently
 * half-full DMA ring, this reports the measured queue depth (frames handed
 * to the hardware minus frames the hardware reports as clocked out).  The
 * measurement is what makes the timing engine's error signal honest:
 *
 *   - it is unaffected by when the playback task happens to be scheduled,
 *     removing the one-sided "late read" noise the model suffers from;
 *   - after a writer stall it correctly reports a near-empty ring, so the
 *     engine sees the real lateness of the content it is about to submit
 *     instead of a fixed 43 ms guess.
 *
 * @param now_us      out: esp_timer_get_time() sampled with the queue depth.
 * @param pipeline_us out: queue depth in microseconds at the output rate.
 * @return false if the backend cannot report a hardware completion cursor,
 *         in which case the caller should fall back to the modelled latency.
 */
bool audio_output_get_pipeline_us(int64_t *now_us, uint32_t *pipeline_us);

/**
 * Number of output-underrun episodes since boot: the DMA clocked out
 * descriptors the playback task never filled, so that much output time was
 * emitted as silence and lost from the playout position.  Non-zero values
 * mean the playback task is being starved.
 */
uint32_t audio_output_get_underruns(void);

/**
 * Cycle the output channel mode: STEREO -> LEFT -> RIGHT -> MONO -> STEREO.
 * The new mode is persisted to NVS.
 * @return the new mode after cycling.
 */
audio_channel_mode_t audio_output_cycle_channel_mode(void);

/**
 * Set the output channel mode directly and persist it to NVS.
 */
void audio_output_set_channel_mode(audio_channel_mode_t mode);

/**
 * Get the current output channel mode.
 */
audio_channel_mode_t audio_output_get_channel_mode(void);

/**
 * True when the DAC configuration already fixes the per-output routing, in
 * which case the mode is forced to STEREO and set/cycle are ignored.
 */
bool audio_output_channel_mode_locked(void);

/**
 * True when a DSP flow makes the channel selection instead of the software
 * downmix. The outputs are then crossover ways rather than left and right, so
 * STEREO means the (L+R)/2 mix and only LEFT and RIGHT pick a single channel.
 */
bool audio_output_channel_mode_in_dsp(void);
