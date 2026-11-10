#include "audio_output.h"
#include "rtsp_server.h"

#include "audio_resample.h"
#include "airplay_esp32.h"
#include "dac.h"
#include "led.h"
#include "settings.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "audio_receiver.h"
#include "audio_timing.h"
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#ifdef CONFIG_DAC_TAS58XX
#include "dac_tas58xx.h"
#endif
#ifdef CONFIG_DAC_TAS57XX
#include "dac_tas57xx.h"
#endif

// SIDE NOTE; providing power from GPIO pins is capped ~20mA.
#if CONFIG_I2S_GND_IO >= 0
#define I2S_GND_PIN CONFIG_I2S_GND_IO
#endif
#if CONFIG_I2S_VCC_IO >= 0
#define I2S_VCC_PIN CONFIG_I2S_VCC_IO
#endif

#define TAG           "audio_output"
#define I2S_SCK_PIN   CONFIG_I2S_SCK_IO
#define I2S_BCK_PIN   CONFIG_I2S_BCK_IO
#define I2S_LRCK_PIN  CONFIG_I2S_WS_IO
#define I2S_DOUT_PIN  CONFIG_I2S_DO_IO
#define OUTPUT_RATE   CONFIG_OUTPUT_SAMPLE_RATE_HZ
#define FRAME_SAMPLES 352
#define PLAYBACK_IDLE_BIT (1U << 0)
#define LOW_BUFFER_THRESHOLD_MS \
  ((uint32_t)I2S_DMA_DESC_NUM * I2S_DMA_FRAME_NUM * 1000U / OUTPUT_RATE)

// DMA ring-buffer configuration.  Total DMA latency (in samples) is
//   I2S_DMA_DESC_NUM × I2S_DMA_FRAME_NUM
// which at OUTPUT_RATE gives the hardware pipeline delay in µs.
//
// 【移植改动】I2S 通道不再由本文件创建：本板 ES8311 与 ES7210 共用 I2S1，
// TX 句柄归 BSP 所有（避免同一端口出现第二个 TX channel），DMA 参数取 BSP 的
// 配置，由 airplay_esp32.h 统一给出。
#define I2S_DMA_DESC_NUM  AIRPLAY_I2S_DMA_DESC_NUM
#define I2S_DMA_FRAME_NUM AIRPLAY_I2S_DMA_FRAME_NUM

/* Max output frames after resampling one input frame */
#define MAX_RESAMPLE_FRAMES \
  ((size_t)((FRAME_SAMPLES + 2) * ((double)OUTPUT_RATE / 44100) + 16))

#if CONFIG_FREERTOS_UNICORE
#define PLAYBACK_CORE 0
#else
#define PLAYBACK_CORE 1
#endif

static i2s_chan_handle_t tx_handle;
static volatile bool flush_requested = false;
static volatile bool playback_running = false;
static volatile bool playback_active = false;   /* 会话进行中才允许写 DMA */
static bool playback_stopped = true;            /* 停写及 DMA 复位均已确认 */
static SemaphoreHandle_t playback_wake = NULL;
static SemaphoreHandle_t playback_lock = NULL;
static EventGroupHandle_t playback_events = NULL;
static TaskHandle_t playback_task_handle = NULL;
static volatile int source_rate = 44100;
static volatile bool resample_reinit_needed = false;
static volatile audio_channel_mode_t channel_mode = AUDIO_CHANNEL_STEREO;
static volatile int32_t local_volume_q15 = 32768;

/*---------------- 诊断计数器（累计值，由监控任务每分钟汇总） ----------------*/
static void output_cursor_reset(void);
static volatile uint32_t diag_frames_read;
static volatile uint32_t diag_bytes_written;
static volatile uint32_t diag_zero_reads;
static volatile uint32_t diag_write_errors;
static volatile uint32_t diag_write_timeouts;
static volatile uint32_t diag_low_buffer_events;
static volatile uint32_t diag_max_write_block_us;
static volatile uint32_t diag_max_loop_gap_us;
static int64_t diag_last_write_us;
static volatile uint32_t diag_last_err;         /* 最近一次写错误码 */
static volatile uint32_t diag_total_frames;     /* 会话累计写入帧 */
static volatile bool diag_first_write_logged;
/* Session summary uses its own peaks: audio_output_get_diag(reset_peaks=true)
 * is called by the per-minute dump, which must not erase the session maxima. */
static volatile uint32_t diag_sess_max_write_block_us;
static volatile uint32_t diag_sess_max_loop_gap_us;
/* Receiver buffer depth sampled once per playback loop (after the first
 * frame was read), for the end-of-session min/avg line. */
static volatile uint32_t diag_buffered_min_ms;
static volatile uint32_t diag_buffered_sum_ms;
static volatile uint32_t diag_buffered_count;
static bool diag_summary_logged;
static uint32_t output_underruns;

void audio_output_get_diag(audio_output_diag_t *out, bool reset_peaks)
{
  if (!out) return;
  out->frames_read = diag_frames_read;
  out->bytes_written = diag_bytes_written;
  out->zero_reads = diag_zero_reads;
  out->write_errors = diag_write_errors;
  out->write_timeouts = diag_write_timeouts;
  out->low_buffer_events = diag_low_buffer_events;
  out->max_write_block_us = diag_max_write_block_us;
  out->max_loop_gap_us = diag_max_loop_gap_us;
  out->last_err = diag_last_err;
  out->total_frames = diag_total_frames;
  out->active = playback_active;
  out->underruns = audio_output_get_underruns();
  if (reset_peaks) {
    diag_max_write_block_us = 0;
    diag_max_loop_gap_us = 0;
  }
}

/* 所有 AirPlay PCM/静音写统一经过这里，确保超时、错误和阻塞时间不漏计。
 *
 * 超时不再丢弃未写部分：i2s_channel_write() 超时时会返回已经写入的字节数，
 * 以前调用方直接丢掉剩下的半块，块边界停在波形中途 → 又是一声爆音。这里把
 * 剩余字节重试 AUDIO_WRITE_RETRIES 次；只有仍然写不进去才放弃，并留下明确的
 * 错误日志（write_errors / last_err），不再静默。 */
static esp_err_t output_write_dma(const void *buf, size_t bytes, size_t *written)
{
  int64_t started_us = esp_timer_get_time();
  if (diag_last_write_us != 0) {
    uint32_t loop_gap_us = (uint32_t)(started_us - diag_last_write_us);
    if (loop_gap_us > diag_max_loop_gap_us) {
      diag_max_loop_gap_us = loop_gap_us;
    }
    if (loop_gap_us > diag_sess_max_loop_gap_us) {
      diag_sess_max_loop_gap_us = loop_gap_us;
    }
  }
  diag_last_write_us = started_us;

  const uint8_t *cursor = (const uint8_t *)buf;
  size_t done = 0;
  int retries = 0;
  esp_err_t err;
  for (;;) {
    size_t chunk = 0;
    err = i2s_channel_write(tx_handle, cursor + done, bytes - done, &chunk,
                            pdMS_TO_TICKS(AUDIO_WRITE_TIMEOUT_MS));
    done += chunk;
    if (err == ESP_OK) {
      if (done >= bytes) {
        break;
      }
      /* Defensive: ESP_OK with a short count should not happen, but keep
       * writing the remainder rather than returning a truncated block. */
    } else if (err == ESP_ERR_TIMEOUT) {
      diag_write_timeouts++;
    } else {
      break; /* hard error (channel disabled/bad args): retrying won't help */
    }
    if (done >= bytes) {
      break;
    }
    if (retries++ >= AUDIO_WRITE_RETRIES) {
      break;
    }
  }
  if (done < bytes && err == ESP_OK) {
    /* 短写且重试预算耗尽：按失败上报，别让调用方以为整块都进了 DMA。 */
    err = ESP_ERR_INVALID_SIZE;
  }
  *written = done;

  uint32_t elapsed_us = (uint32_t)(esp_timer_get_time() - started_us);
  if (elapsed_us > diag_max_write_block_us) {
    diag_max_write_block_us = elapsed_us;
  }
  if (elapsed_us > diag_sess_max_write_block_us) {
    diag_sess_max_write_block_us = elapsed_us;
  }
  if (err != ESP_OK) {
    diag_write_errors++;
    diag_last_err = (uint32_t)err;
  }
  return err;
}

/* disable/enable 会清 TX DMA；先 mute 并等一个 descriptor，避免从任意波形
 * 位置硬切。只操作 TX，不碰接收缓冲、锚点或重采样输入。 */
static esp_err_t output_dma_reset(const char *reason)
{
  if (!tx_handle) {
    return ESP_ERR_INVALID_STATE;
  }
  esp_err_t ret = airplay_esp32_set_output_mute(true);
  if (ret != ESP_OK) {
    ESP_LOGW(TAG, "DMA reset mute failed (%s): %s", reason, esp_err_to_name(ret));
  }
  uint32_t descriptor_ms =
      (I2S_DMA_FRAME_NUM * 1000U + OUTPUT_RATE - 1U) / OUTPUT_RATE;
  vTaskDelay(pdMS_TO_TICKS(descriptor_ms) + 1);

  esp_err_t err = i2s_channel_disable(tx_handle);
  if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
    /* 已 disabled 时也重新 enable，保证起播后通道处于确定状态。 */
    err = i2s_channel_enable(tx_handle);
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "DMA reset failed (%s): %s", reason, esp_err_to_name(err));
    ret = err;
  }
  esp_err_t unmute_err = airplay_esp32_set_output_mute(false);
  if (unmute_err != ESP_OK) {
    ESP_LOGE(TAG, "DMA reset unmute failed (%s): %s", reason,
             esp_err_to_name(unmute_err));
    if (ret == ESP_OK) {
      ret = unmute_err;
    }
  }
  return ret;
}

/* 会话结束汇总：计数器在会话开始时清零，这里直接读绝对值（不依赖分钟 dump
 * 的增量）。max_* 用会话专用的峰值，不会被 get_diag(reset_peaks=true) 抹掉。 */
static void audio_output_log_session_summary(void)
{
  if (diag_summary_logged) {
    return;
  }
  diag_summary_logged = true;
  uint32_t min_ms =
      diag_buffered_min_ms == UINT32_MAX ? 0 : diag_buffered_min_ms;
  uint32_t avg_ms =
      diag_buffered_count ? diag_buffered_sum_ms / diag_buffered_count : 0;
  ESP_LOGI(TAG,
           "session summary: underruns=%u low_buffer_events=%u "
           "write_timeouts=%u max_loop_gap_us=%u max_write_block_us=%u "
           "buffered_ms(min/avg)=%u/%u frames=%u",
           (unsigned)audio_output_get_underruns(),
           (unsigned)diag_low_buffer_events,
           (unsigned)diag_write_timeouts,
           (unsigned)diag_sess_max_loop_gap_us,
           (unsigned)diag_sess_max_write_block_us, (unsigned)min_ms,
           (unsigned)avg_ms, (unsigned)diag_total_frames);
}

static esp_err_t audio_output_set_active_internal(bool active, bool flush_receiver)
{
  if (playback_lock == NULL) {
    return ESP_ERR_INVALID_STATE;
  }
  if (xSemaphoreTake(playback_lock, pdMS_TO_TICKS(250)) != pdTRUE) {
    ESP_LOGW(TAG, "playback state lock timeout, keep current state");
    return ESP_ERR_TIMEOUT;
  }

  /* 状态判断必须串行化；暂停后的会话结束仍要补做接收缓冲清场。 */
  if (playback_active == active && (active || playback_stopped)) {
    if (!active && flush_receiver) {
      audio_receiver_flush();
      audio_resample_reset();
      output_cursor_reset();
      /* 若会话先被告警 pause 停写、随后才收到 session end，这里是唯一
       * 的收尾路径，仍然要留下本会话汇总（log 内部有一次性保护）。 */
      audio_output_log_session_summary();
    }
    xSemaphoreGive(playback_lock);
    return ESP_OK;
  }

  esp_err_t ret = ESP_OK;
  if (active) {
    /* 清掉上一轮 16kHz 提示音的 TX 残留，但不清接收缓冲。 */
    ret = output_dma_reset("session start");
    if (ret != ESP_OK) {
      xSemaphoreGive(playback_lock);
      return ret;
    }
    /* 启动不能清接收缓冲：兜底会话由首个音频包触发，此时锚点和 PCM
     * 已经建立；清掉后 buffered 流可能没有下一次锚点而永久无声。 */
    flush_requested = false;
    /* 会话级抖动目标：默认 2ms 已被现场证明撑不住 WiFi 抖动。这里再显式设置
     * 一次，保证即使时序层被重新 init 也按 200ms 起播。 */
    audio_receiver_set_output_latency_us(AUDIO_JITTER_BUFFER_TARGET_US);
    ESP_LOGI(TAG, "jitter buffer target=%" PRIu32 " us (requested %u us)",
             audio_receiver_get_output_latency_us(),
             (unsigned)AUDIO_JITTER_BUFFER_TARGET_US);
    diag_frames_read = 0;
    diag_bytes_written = 0;
    diag_zero_reads = 0;
    diag_write_errors = 0;
    diag_write_timeouts = 0;
    diag_low_buffer_events = 0;
    diag_max_write_block_us = 0;
    diag_max_loop_gap_us = 0;
    diag_sess_max_write_block_us = 0;
    diag_sess_max_loop_gap_us = 0;
    diag_buffered_min_ms = UINT32_MAX;
    diag_buffered_sum_ms = 0;
    diag_buffered_count = 0;
    diag_summary_logged = false;
    diag_last_write_us = 0;
    diag_last_err = 0;
    diag_total_frames = 0;
    diag_first_write_logged = false;
    __atomic_store_n(&output_underruns, 0, __ATOMIC_RELAXED);
    output_cursor_reset();
    if (playback_events) {
      xEventGroupClearBits(playback_events, PLAYBACK_IDLE_BIT);
    }
    playback_active = true;
    playback_stopped = false;
    if (playback_wake) {
      xSemaphoreGive(playback_wake);
    }
    ESP_LOGI(TAG, "playback ACTIVE (tx=%p)", (void *)tx_handle);
  } else {
    if (playback_events && playback_task_handle) {
      xEventGroupClearBits(playback_events, PLAYBACK_IDLE_BIT);
    }
    playback_active = false;
    playback_stopped = false;
    flush_requested = false;
    if (playback_wake) {
      xSemaphoreGive(playback_wake);
    }

    /* 单次写最坏 AUDIO_WRITE_TIMEOUT_MS×(AUDIO_WRITE_RETRIES+1) = 300ms，
     * idle 等待必须覆盖它，否则会把"还在重试"误判成"停不下来"。
     * 超时则绝不再 disable/enable，避免与仍在写的任务形成竞态。 */
    bool idle = true;
    if (playback_events && playback_task_handle) {
      const TickType_t idle_wait = pdMS_TO_TICKS(
          AUDIO_WRITE_TIMEOUT_MS * (AUDIO_WRITE_RETRIES + 1) + 50);
      idle = xEventGroupWaitBits(playback_events, PLAYBACK_IDLE_BIT, pdTRUE,
                                 pdTRUE, idle_wait) != 0;
    }
    if (idle && tx_handle) {
      ret = output_dma_reset(flush_receiver ? "session stop" : "pause");
      if (ret == ESP_OK) {
        playback_stopped = true;
      }
      if (flush_receiver) {
        audio_receiver_flush();
      }
      audio_resample_reset();
      output_cursor_reset();
      if (ret == ESP_OK) {
        ESP_LOGI(TAG, "playback IDLE");
      }
    } else if (idle) {
      /* 没有 TX 句柄时播放任务同样已经确认 idle。 */
      playback_stopped = true;
    } else {
      ESP_LOGW(TAG, "playback idle ack timeout; skip DMA reset");
      ret = ESP_ERR_TIMEOUT;
    }
    /* 只在确认停写后汇总，否则播放任务可能还在更新计数器。 */
    if (flush_receiver && idle) {
      audio_output_log_session_summary();
    }
  }
  xSemaphoreGive(playback_lock);
  return ret;
}

esp_err_t audio_output_set_active(bool active)
{
  return audio_output_set_active_internal(active, true);
}

esp_err_t audio_output_pause(void)
{
  return audio_output_set_active_internal(false, false);
}

bool audio_output_is_active(void)
{
  return playback_active;
}

/* Live output cursor.  output_submitted_frames advances after a successful
 * i2s_channel_write(); output_sent_frames is advanced by the TX DMA
 * completion ISR.  Their difference is the amount of audio queued ahead of
 * the next write, i.e. the real pipeline delay.
 *
 * auto_clear keeps the DMA clocking descriptors even when the writer stalls,
 * so sent can overtake submitted.  The excess is output time that was played
 * as silence and can never be recovered; it is folded into
 * output_lost_frames so that the queue depth stays non-negative and the
 * cursor keeps a stable meaning across a starvation episode. */
static uint64_t output_submitted_frames;
static uint64_t output_sent_frames;
static uint64_t output_lost_frames;

static bool IRAM_ATTR audio_output_on_sent(i2s_chan_handle_t handle,
                                           i2s_event_data_t *event,
                                           void *user_ctx) {
  (void)handle;
  (void)user_ctx;
  if (event && event->size > 0) {
    __atomic_add_fetch(&output_sent_frames,
                       (uint64_t)(event->size / (2U * sizeof(int16_t))),
                       __ATOMIC_RELAXED);
  }
  return false;
}

static void output_cursor_reset(void) {
  __atomic_store_n(&output_submitted_frames, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&output_sent_frames, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&output_lost_frames, 0, __ATOMIC_RELAXED);
}

/* Frames queued in the DMA ring ahead of the next write.  Called from the
 * playback task only, which is also the sole writer of the submitted and
 * lost counters, so the rebase below needs no lock. */
static uint32_t output_queued_frames(void) {
  uint64_t submitted =
      __atomic_load_n(&output_submitted_frames, __ATOMIC_RELAXED);
  uint64_t lost = __atomic_load_n(&output_lost_frames, __ATOMIC_RELAXED);
  uint64_t sent = __atomic_load_n(&output_sent_frames, __ATOMIC_RELAXED);

  if (sent > submitted + lost) {
    /* The ring ran dry: rebase so queued reads 0 and remember how much
     * output time went out as silence. */
    __atomic_store_n(&output_lost_frames, sent - submitted, __ATOMIC_RELAXED);
    /* auto_clear 在启动/空闲时也会让 sent 前进；只有会话中且首次提交
     * 成功后才算真实 underrun，避免启动假阳性。 */
    if (playback_active && submitted > 0) {
      output_underruns++;
    }
    return 0;
  }

  uint64_t queued = submitted + lost - sent;
  const uint64_t ring = (uint64_t)I2S_DMA_DESC_NUM * I2S_DMA_FRAME_NUM;
  return queued > ring ? (uint32_t)ring : (uint32_t)queued;
}

/* A bi-amp hybrid flow drives one output per crossover way, so there is no
 * left and right to pick from downstream — the DSP's input mixer makes the
 * selection instead, and the software downmix has to stand aside. */
bool audio_output_channel_mode_in_dsp(void) {
#ifdef CONFIG_DAC_TAS57XX
  return dac_tas57xx_has_input_mix();
#else
  return false;
#endif
}

static void push_channel_mode_to_dsp(audio_channel_mode_t mode) {
#ifdef CONFIG_DAC_TAS57XX
  dac_tas57xx_set_input_source(mode == AUDIO_CHANNEL_LEFT ? TAS57XX_INPUT_LEFT
                               : mode == AUDIO_CHANNEL_RIGHT
                                   ? TAS57XX_INPUT_RIGHT
                                   : TAS57XX_INPUT_MIX);
#else
  (void)mode;
#endif
}

static void apply_volume(int16_t *buf, size_t n) {
#ifndef CONFIG_DAC_CONTROLS_VOLUME
  // Ramp toward the target gain instead of applying volume changes
  // instantly.  An abrupt gain step mid-waveform is a discontinuity scaled
  // by the signal's current amplitude — the classic volume "zipper" click,
  // audible on every step of the sender's volume slider.  Approach the
  // target exponentially, stepping once per stereo frame (even indices) so
  // both channels always carry the same gain; the /256 divisor gives a
  // ~3 ms time constant and a worst-case per-frame gain step of ~0.4%,
  // with a minimum step of 1 so the ramp always completes.
  static int32_t cur_q15 = -1;
  int32_t target = (airplay_get_volume_q15() * local_volume_q15) >> 15;
  if (cur_q15 < 0) {
    cur_q15 = target; // first call: no audio has played yet, jump silently
  }
  for (size_t i = 0; i < n; i++) {
    if ((i & 1) == 0 && cur_q15 != target) {
      int32_t diff = target - cur_q15;
      int32_t step = diff / 256;
      if (step == 0) {
        step = diff > 0 ? 1 : -1;
      }
      cur_q15 += step;
    }
    buf[i] = (int16_t)(((int32_t)buf[i] * cur_q15) >> 15);
  }
#endif
}

void airplay_esp32_set_local_volume(int percent) {
  if (percent < 0) percent = 0;
  if (percent > 100) percent = 100;
  int32_t local_q15 = (percent * 32768) / 100;
  local_volume_q15 = local_q15;
  int32_t remote_q15 = airplay_get_volume_q15();
  ESP_LOGI(TAG, "AirPlay gain: local=%d%% remote_q15=%ld local_q15=%ld combined_q15=%ld",
           percent, (long)remote_q15, (long)local_q15,
           (long)((remote_q15 * local_q15) >> 15));
}

// Apply the selected channel mode to an interleaved stereo buffer (L,R,...).
// LEFT/RIGHT route the chosen source channel to BOTH outputs so the selected
// track is heard from both speakers; MONO plays the (L+R)/2 downmix on both
// outputs; STEREO leaves the buffer untouched.
static void apply_channel_mode(int16_t *buf, size_t frames) {
  if (audio_output_channel_mode_in_dsp()) {
    return;
  }
  audio_channel_mode_t mode = channel_mode;
  if (mode == AUDIO_CHANNEL_STEREO) {
    return;
  }
  if (mode == AUDIO_CHANNEL_MONO) {
    for (size_t i = 0; i < frames; i++) {
      int16_t m = (int16_t)(((int32_t)buf[i * 2] + buf[i * 2 + 1]) / 2);
      buf[i * 2] = m;
      buf[i * 2 + 1] = m;
    }
    return;
  }
  size_t src = (mode == AUDIO_CHANNEL_RIGHT) ? 1 : 0;
  for (size_t i = 0; i < frames; i++) {
    int16_t s = buf[i * 2 + src];
    buf[i * 2] = s;
    buf[i * 2 + 1] = s;
  }
}

static void playback_task(void *arg) {
  int16_t *pcm = malloc((size_t)(FRAME_SAMPLES + 1) * 2 * sizeof(int16_t));
  int16_t *silence = calloc((size_t)FRAME_SAMPLES * 2, sizeof(int16_t));
  int16_t *resample_buf = malloc(MAX_RESAMPLE_FRAMES * 2 * sizeof(int16_t));
  if (!pcm || !silence || !resample_buf) {
    ESP_LOGE(TAG, "Failed to allocate buffers");
    free(pcm);
    free(silence);
    playback_task_handle = NULL;
    free(resample_buf);
    vTaskDelete(NULL);
    return;
  }

  size_t written;
  bool low_buffer_active = false;

  /* 欠载/恢复防爆音：AUDIO_FADE_US ≈ 3ms（44.1kHz 下 132 采样）。
   * last_l/r 是最近一次真正写进 DMA 的采样；欠载时从这个值线性降到 0，
   * 恢复时第一块真实 PCM 再从 0 线性升到原幅度。 */
  size_t fade_n = (size_t)(((uint64_t)OUTPUT_RATE * AUDIO_FADE_US) / 1000000ULL);
  if (fade_n > FRAME_SAMPLES) {
    fade_n = FRAME_SAMPLES;
  }
  if (fade_n < 2) {
    fade_n = 2;
  }
  int16_t last_l = 0;
  int16_t last_r = 0;
  bool in_underrun = false;

  while (playback_running) {
    if (!playback_active) {
      low_buffer_active = false;
      in_underrun = false;
      last_l = 0;
      last_r = 0;
      /* 空闲期的间隔不是调度抖动，别让它污染会话 max_loop_gap_us。 */
      diag_last_write_us = 0;
      /* 空闲期不写 DMA：否则静音会与提示音抢同一个 TX ring。
       * 会话开始时 audio_output_set_active(true) 会给信号量唤醒。 */
      if (playback_events) {
        xEventGroupSetBits(playback_events, PLAYBACK_IDLE_BIT);
      }
      if (playback_wake) {
        xSemaphoreTake(playback_wake, pdMS_TO_TICKS(200));
      } else {
        vTaskDelay(pdMS_TO_TICKS(50));
      }
      continue;
    }

    if (resample_reinit_needed) {
      resample_reinit_needed = false;
      audio_resample_init((uint32_t)source_rate, OUTPUT_RATE, 2);
    }
    if (flush_requested) {
      flush_requested = false;
      audio_resample_reset();
      esp_err_t err = output_dma_reset("flush");
      output_cursor_reset();
      if (err != ESP_OK) {
        ESP_LOGW(TAG, "flush DMA reset failed: %s", esp_err_to_name(err));
      }
      /* DMA 清场后队列里没有残留波形，重新从零开始，不要跨 flush 渐隐。 */
      in_underrun = false;
      last_l = 0;
      last_r = 0;
      /* mute + 等 descriptor + disable/enable 是主动清场，不算调度间隙。 */
      diag_last_write_us = 0;
    }
    uint32_t buffered_ms = audio_receiver_get_buffer_ms();
    /* 起播前的 0 不代表欠载，从读到第一帧之后才开始统计 min/avg。 */
    if (diag_frames_read > 0) {
      if (buffered_ms < diag_buffered_min_ms) {
        diag_buffered_min_ms = buffered_ms;
      }
      diag_buffered_sum_ms += buffered_ms;
      diag_buffered_count++;
    }
    if (buffered_ms < LOW_BUFFER_THRESHOLD_MS) {
      /* 只统计进入低水位的事件，避免空缓冲期间每 8ms 重复计数。 */
      if (!low_buffer_active) {
        diag_low_buffer_events++;
        low_buffer_active = true;
      }
    } else {
      low_buffer_active = false;
    }
    size_t samples = audio_receiver_read(pcm, FRAME_SAMPLES + 1);
    if (samples > 0) {
      diag_frames_read++;
      int16_t *play_buf = pcm;
      size_t play_samples = samples;
      if (audio_resample_is_active()) {
        play_samples = audio_resample_process(pcm, samples, resample_buf,
                                              MAX_RESAMPLE_FRAMES);
        play_buf = resample_buf;
      }
      apply_volume(play_buf, play_samples * 2);
      apply_channel_mode(play_buf, play_samples);
      if (in_underrun) {
        /* 退出欠载：第一块真实 PCM 前 fade_n 个采样 0 → 原幅度。 */
        size_t n = play_samples < fade_n ? play_samples : fade_n;
        for (size_t i = 0; i < n; i++) {
          int32_t g = (int32_t)((i * 32767U) / (n > 1 ? n - 1 : 1));
          play_buf[2 * i] = (int16_t)(((int32_t)play_buf[2 * i] * g) >> 15);
          play_buf[2 * i + 1] =
              (int16_t)(((int32_t)play_buf[2 * i + 1] * g) >> 15);
        }
        in_underrun = false;
      }
      led_audio_feed(play_buf, play_samples);
      esp_err_t werr = output_write_dma(play_buf,
                                        play_samples * 2 * sizeof(int16_t),
                                        &written);
      size_t frames_written = written / (2U * sizeof(int16_t));
      if (frames_written > 0) {
        last_l = play_buf[(frames_written - 1) * 2];
        last_r = play_buf[(frames_written - 1) * 2 + 1];
      }
      /* 超时也可能已经写入一部分；无论返回值如何都推进硬件时间轴。 */
      __atomic_add_fetch(&output_submitted_frames,
                         (uint64_t)(written / (2U * sizeof(int16_t))),
                         __ATOMIC_RELAXED);
      diag_bytes_written += (uint32_t)written;
      if (werr == ESP_OK) {
        diag_total_frames += (uint32_t)play_samples;
        if (!diag_first_write_logged) {
          diag_first_write_logged = true;
          ESP_LOGI(TAG, "first PCM write: %u frames (%u bytes), tx=%p",
                   (unsigned)play_samples, (unsigned)written, (void *)tx_handle);
        }
      } else {
        /* 重试后仍未写完：保留首条错误日志，后续由 audioq 汇总。 */
        if (diag_write_errors <= 3) {
          ESP_LOGE(TAG, "i2s write failed: %s (%d), samples=%u written=%u/%u",
                   esp_err_to_name(werr), werr, (unsigned)play_samples,
                   (unsigned)written,
                   (unsigned)(play_samples * 2 * sizeof(int16_t)));
        }
      }
      taskYIELD();
    } else {
      diag_zero_reads++;
      // Receiver underflow — output a frame of silence.  Block on the DMA
      // write (bounded timeout) so the write itself paces the loop, instead of a
      // short timeout plus vTaskDelay(1) which produced jittery silence.
      if (!in_underrun) {
        /* 进入欠载：上一块已经进了 DMA，无法再改；用最后送达的采样值做
         * 3ms 线性渐隐块补在它后面，再接纯静音，避免"任意波形 → 0"的阶跃。 */
        for (size_t i = 0; i < fade_n; i++) {
          int32_t g = (int32_t)(((fade_n - 1 - i) * 32767U) /
                                (fade_n > 1 ? fade_n - 1 : 1));
          silence[2 * i] = (int16_t)(((int32_t)last_l * g) >> 15);
          silence[2 * i + 1] = (int16_t)(((int32_t)last_r * g) >> 15);
        }
        if (fade_n < FRAME_SAMPLES) {
          memset(silence + fade_n * 2, 0,
                 (size_t)(FRAME_SAMPLES - fade_n) * 2 * sizeof(int16_t));
        }
        in_underrun = true;
      }
      led_audio_feed(silence, FRAME_SAMPLES);
      (void)output_write_dma(silence,
                             (size_t)FRAME_SAMPLES * 2 * sizeof(int16_t),
                             &written);
      if (in_underrun) {
        /* 渐隐只发一次；后续欠载块必须是纯零，否则会反复重放斜坡。 */
        memset(silence, 0, fade_n * 2 * sizeof(int16_t));
      }
      __atomic_add_fetch(&output_submitted_frames,
                         (uint64_t)(written / (2U * sizeof(int16_t))),
                         __ATOMIC_RELAXED);
      diag_bytes_written += (uint32_t)written;
    }
  }

  free(pcm);
  free(silence);
  playback_task_handle = NULL;
  vTaskDelete(NULL);
}

esp_err_t audio_output_init(void) {
  uint8_t saved_mode;
  if (settings_get_channel_mode(&saved_mode) == ESP_OK &&
      saved_mode <= AUDIO_CHANNEL_MONO) {
    channel_mode = (audio_channel_mode_t)saved_mode;
    ESP_LOGI(TAG, "Loaded channel mode: %d", saved_mode);
  }

  if (channel_mode != AUDIO_CHANNEL_STEREO &&
      audio_output_channel_mode_locked()) {
    ESP_LOGI(TAG, "Dual DAC output: ignoring saved channel mode");
    // Not persisted: the preference is only meaningless while two amps are
    // fitted, so keep it for if the board is ever reconfigured.
    channel_mode = AUDIO_CHANNEL_STEREO;
  }
  push_channel_mode_to_dsp(channel_mode);

  /* 【移植改动】不再自建 I2S 通道，改为借用 BSP 的 I2S1 TX 句柄。
   * 采样率/位宽由 main 的 audio_out_airplay_begin() 在会话开始时统一切到
   * 44.1kHz/16bit/立体声（含 ES8311 重配），因此这里不碰时钟。 */
  tx_handle = (i2s_chan_handle_t)airplay_get_i2s_tx_handle();
  ESP_RETURN_ON_FALSE(tx_handle != NULL, ESP_ERR_INVALID_STATE, TAG,
                      "shared I2S TX handle not provided by BSP");

  // TX completion callback drives the live output cursor used by the timing
  // engine (see audio_output_get_pipeline_us).
  const i2s_event_callbacks_t callbacks = {
      .on_recv = NULL,
      .on_recv_q_ovf = NULL,
      .on_sent = audio_output_on_sent,
      .on_send_q_ovf = NULL,
  };
  /* ESP-IDF 要求事件回调必须在 i2s_channel_enable() 之前注册；
   * BSP 初始化时已 enable 共享通道，这里先 disable→注册→再 enable 恢复。 */
  i2s_channel_disable(tx_handle);
  ESP_RETURN_ON_ERROR(
      i2s_channel_register_event_callback(tx_handle, &callbacks, NULL), TAG,
      "event callback registration failed");
  i2s_channel_enable(tx_handle);
  output_cursor_reset();

  ESP_LOGI(TAG, "borrowed BSP I2S TX: Rate=%u, DMA_Desc=%d, DMA_Frame=%d",
           (unsigned int)OUTPUT_RATE, I2S_DMA_DESC_NUM, I2S_DMA_FRAME_NUM);

  dac_on_i2s_started();

  audio_resample_init(44100, OUTPUT_RATE, 2);

  return ESP_OK;
}

void audio_output_start(void) {
  if (playback_task_handle != NULL) {
    return; // already running
  }
  playback_running = true;
  // The DMA has been free-running (A2DP, or plain silence) since the last
  // AirPlay session, so the cursor carries an arbitrary submitted/sent skew.
  // Start the new session from a clean slate.
  output_cursor_reset();
  /* 播放任务常驻（服务启动即创建），靠 playback_active 门控是否写 DMA：
   * 空闲期不写静音，把 TX 让给本机提示音；会话开始立刻开写。 */
  playback_active = false;
  playback_stopped = true;
  if (playback_wake == NULL) {
    playback_wake = xSemaphoreCreateBinary();
  }
  if (playback_lock == NULL) {
    playback_lock = xSemaphoreCreateMutex();
  }
  if (playback_events == NULL) {
    playback_events = xEventGroupCreate();
  }
  xTaskCreatePinnedToCore(playback_task, "audio_play", 4096, NULL,
                          AUDIO_PLAYBACK_TASK_PRIORITY, &playback_task_handle,
                          PLAYBACK_CORE);
  ESP_LOGI(TAG, "audio_play: core=%d prio=%d (must outrank every audio source)",
           PLAYBACK_CORE, AUDIO_PLAYBACK_TASK_PRIORITY);
  ESP_LOGI(TAG, "playback task created (idle until session begins)");
}

void audio_output_stop(void) {
  if (playback_task_handle == NULL) {
    return;
  }
  playback_active = false;
  playback_running = false;
  if (playback_wake) {
    xSemaphoreGive(playback_wake);
  }
  // Wait for task to exit cleanly
  int timeout = 40;
  while (playback_task_handle != NULL && timeout-- > 0) {
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  if (playback_task_handle != NULL) {
    ESP_LOGW(TAG, "Playback task did not exit within timeout");
  } else {
    ESP_LOGI(TAG, "Playback task stopped");
  }
}

esp_err_t audio_output_write(const void *data, size_t bytes, TickType_t wait) {
  size_t written = 0;
  return i2s_channel_write(tx_handle, data, bytes, &written, wait);
}

void audio_output_set_sample_rate(uint32_t rate) {
  // Only safe to call when no writer task is actively using I2S
  // (AirPlay playback task must be stopped, BT calls this before
  // the I2S writer task starts consuming data)
  ESP_LOGI(TAG, "Setting sample rate to %" PRIu32 " Hz", rate);
  i2s_channel_disable(tx_handle);
  i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate);
  i2s_channel_reconfig_std_clock(tx_handle, &clk_cfg);
  output_cursor_reset();
  i2s_channel_enable(tx_handle);
  dac_on_i2s_started();
}

void audio_output_flush(void) {
  flush_requested = true;
}

void audio_output_set_source_rate(int rate) {
  if (rate > 0 && rate != source_rate) {
    source_rate = rate;
    resample_reinit_needed = true;
  }
}

uint32_t audio_output_get_hardware_latency_us(void) {
  // Delay between i2s_channel_write() accepting a sample and that sample
  // leaving the DAC.  This is the DMA ring occupancy AHEAD of the newly
  // written data, which is NOT the full ring: i2s_channel_write() blocks
  // only until space frees, so the writer refills as soon as a descriptor
  // completes and steady-state occupancy oscillates between
  // (DESC_NUM - 1) and DESC_NUM descriptors.
  //
  // Using the full ring (DESC_NUM) overstates the delay by half a
  // descriptor on average — 2.9 ms at 44.1 kHz with the config below — and
  // that bias lands directly in compute_early_us(), pushing every frame
  // toward the "late" side of the threshold.  Model the midpoint instead:
  //   (DESC_NUM - 0.5) x FRAME_NUM == (2*DESC_NUM - 1) x FRAME_NUM / 2
  // The residual +/-2.9 ms swing is real jitter that the drift servo in
  // audio_timing.c absorbs; only the constant bias is removed here.
  return (uint32_t)((((uint64_t)(2 * I2S_DMA_DESC_NUM - 1) * I2S_DMA_FRAME_NUM *
                      1000000ULL) /
                     2) /
                    OUTPUT_RATE);
}

bool audio_output_get_pipeline_us(int64_t *now_us, uint32_t *pipeline_us) {
  // Sample the queue depth first, then the clock: any DMA completion that
  // lands between the two makes the reported depth slightly stale in the
  // conservative direction (we believe the pipeline is fuller, i.e. that the
  // next sample plays later, than it really is).  The error is bounded by
  // one descriptor period and is absorbed by the position servo.
  uint32_t queued = output_queued_frames();
  if (now_us) {
    *now_us = esp_timer_get_time();
  }
  if (pipeline_us) {
    *pipeline_us = (uint32_t)(((uint64_t)queued * 1000000ULL) / OUTPUT_RATE);
  }
  return true;
}

uint32_t audio_output_get_underruns(void) {
  return __atomic_load_n(&output_underruns, __ATOMIC_RELAXED);
}

/* With two amplifiers the DAC configuration already fixes the routing, so a
 * channel selection on top of that would only mute a speaker. */
bool audio_output_channel_mode_locked(void) {
#ifdef CONFIG_DAC_TAS58XX
  if (dac_tas58xx_get_device_count() > 1) {
    return true;
  }
#endif
#ifdef CONFIG_DAC_TAS57XX
  if (dac_tas57xx_get_device_count() > 1) {
    return true;
  }
#endif
  return false;
}

audio_channel_mode_t audio_output_cycle_channel_mode(void) {
  if (audio_output_channel_mode_locked()) {
    return channel_mode;
  }
  audio_channel_mode_t next;
  switch (channel_mode) {
  case AUDIO_CHANNEL_STEREO:
    next = AUDIO_CHANNEL_LEFT;
    break;
  case AUDIO_CHANNEL_LEFT:
    next = AUDIO_CHANNEL_RIGHT;
    break;
  case AUDIO_CHANNEL_RIGHT:
    next = AUDIO_CHANNEL_MONO;
    break;
  default:
    next = AUDIO_CHANNEL_STEREO;
    break;
  }
  audio_output_set_channel_mode(next);
  return next;
}

void audio_output_set_channel_mode(audio_channel_mode_t mode) {
  if (audio_output_channel_mode_locked()) {
    return;
  }
  if (mode > AUDIO_CHANNEL_MONO) {
    mode = AUDIO_CHANNEL_STEREO;
  }
  channel_mode = mode;
  settings_set_channel_mode((uint8_t)mode);
  push_channel_mode_to_dsp(mode);
  ESP_LOGI(TAG, "Channel mode: %s",
           mode == AUDIO_CHANNEL_LEFT    ? "LEFT only"
           : mode == AUDIO_CHANNEL_RIGHT ? "RIGHT only"
           : mode == AUDIO_CHANNEL_MONO  ? "MONO (L+R)"
                                         : "STEREO");
}

audio_channel_mode_t audio_output_get_channel_mode(void) {
  return channel_mode;
}
