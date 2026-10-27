#pragma once

/*
 * airplay_tasks —— 核间分工约定（ESP32-S3 双核）
 *
 * Core 0（UI 核）：LVGL 任务、手势、BOOT 键、主任务（intent router）
 * Core 1（音频核）：AirPlay 播放、RTSP/事件端口、抖动缓冲读线程、解码、
 *                  会话/监控任务、封面解码、麦克风 RMS、提示音
 *
 * 这样滑屏重绘（PSRAM + SPI）与音频收包/解码互不抢占；播放任务优先级
 * 必须高于所有音频源任务，否则收包突发会把 DMA 饿空（见 audio_output.h）。
 */

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#if CONFIG_FREERTOS_UNICORE
#define AIRPLAY_UI_CORE    0
#define AIRPLAY_AUDIO_CORE 0
#else
#define AIRPLAY_UI_CORE    0
#define AIRPLAY_AUDIO_CORE 1
#endif

/* 便于在创建处打一行统一格式的日志 */
#define AIRPLAY_TASK_LOG(name, core, prio) \
    ESP_LOGI("tasks", "%s: core=%d prio=%d", (name), (int)(core), (int)(prio))
