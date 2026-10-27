#pragma once

/*
 * a2dp_sink.h —— 蓝牙 A2DP 垫片
 *
 * 上游支持用蓝牙 A2DP 从手机收音频（仅 ESP32 经典蓝牙型号可用，ESP32-S3 本来
 * 就没有经典蓝牙）。本工程不启用该功能，这里给出空实现，让 playback_control.c
 * 里「把操作转发给蓝牙源」的分支退化成 no-op。
 */

#include <stdbool.h>
#include "esp_err.h"

typedef void (*bt_a2dp_state_cb_t)(bool connected);

static inline esp_err_t bt_a2dp_sink_init(const char *device_name, bt_a2dp_state_cb_t state_cb)
{
    (void)device_name;
    (void)state_cb;
    return ESP_ERR_NOT_SUPPORTED;
}

static inline bool bt_a2dp_sink_is_connected(void) { return false; }

static inline void bt_a2dp_sink_set_discoverable(bool discoverable) { (void)discoverable; }

static inline esp_err_t bt_a2dp_sink_suspend(void) { return ESP_ERR_NOT_SUPPORTED; }

static inline esp_err_t bt_a2dp_sink_resume(void) { return ESP_ERR_NOT_SUPPORTED; }

static inline void bt_a2dp_send_playpause(void) {}
static inline void bt_a2dp_send_volume_up(void) {}
static inline void bt_a2dp_send_volume_down(void) {}
static inline void bt_a2dp_send_next(void) {}
static inline void bt_a2dp_send_prev(void) {}
