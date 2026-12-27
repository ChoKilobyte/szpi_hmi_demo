/* 从 LittleFS 当前活动 bank 按需加载宠物 P4I 帧（有界单组 PSRAM 缓存）。
 * 锁等待、文件读取、PSRAM 分配都有超时/大小校验，失败给调用方空帧走静态占位。 */

#include "ui_pet_frames.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "asset_io.h"
#include "asset_store.h"
#include "s3_hd_render.h"

static const char *TAG = "ui_pet_frames";

#define PET_MAX_FRAME_BYTES    100000U /* 与 pet_p4_image.h PET_IMAGE_MAX_BYTES 一致 */
#define PET_MIN_FRAME_BYTES    16U
#define PET_LOCK_TIMEOUT_MS    200
#define PET_GROUP_TIMEOUT_MS   2500
#define PET_FILE_TIMEOUT_MS    1000
#define PET_RETRY_COOLDOWN_US  (5LL * 1000 * 1000)

static ui_pet_frame_t s_frames[4];
static const ui_pet_frame_t s_empty_frames[4];
static uint8_t *s_frame_bufs[4];
static bool s_group_loaded;
static int s_cached_group = -1;
static int64_t s_retry_after_us;
static int64_t s_lock_warn_us;

static SemaphoreHandle_t s_lock;
static const ui_pet_frame_t *group_locked(int group, int *count, int *interval_ms);

static void clear_cached_frames(void)
{
    for (int i = 0; i < 4; i++) {
        if (s_frame_bufs[i]) {
            heap_caps_free(s_frame_bufs[i]);
            s_frame_bufs[i] = NULL;
        }
        s_frames[i].data = NULL;
        s_frames[i].size = 0;
    }
    s_group_loaded = false;
}

const ui_pet_frame_t *ui_pet_frames_group(int group, int *count, int *interval_ms)
{
    if (!s_lock) {
        SemaphoreHandle_t m = xSemaphoreCreateMutex();
        if (m) s_lock = m;
    }
    if (!s_lock) {
        if (count) *count = 4;
        if (interval_ms) *interval_ms = 125;
        return s_empty_frames;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(PET_LOCK_TIMEOUT_MS)) != pdTRUE) {
        int64_t now = esp_timer_get_time();
        if (now - s_lock_warn_us > 1000000) {
            s_lock_warn_us = now;
            ESP_LOGW(TAG, "pet frames lock timeout (%d ms), using static placeholder",
                     PET_LOCK_TIMEOUT_MS);
        }
        if (count) *count = 4;
        if (interval_ms) *interval_ms = 125;
        return s_empty_frames;
    }
    const ui_pet_frame_t *ret = group_locked(group, count, interval_ms);
    xSemaphoreGive(s_lock);
    return ret;
}

static const ui_pet_frame_t *group_locked(int group, int *count, int *interval_ms)
{
    if (count) *count = 4;
    if (interval_ms) *interval_ms = 125;
    const char *base = "idle";
    if (group == UI_PET_GROUP_WAITING) {
        base = "waiting";
    } else if (group == UI_PET_GROUP_JUMPING) {
        base = "jumping";
        if (interval_ms) *interval_ms = 83;
    }

    if (s_cached_group == group &&
        (s_group_loaded || esp_timer_get_time() < s_retry_after_us)) {
        return s_frames;
    }

    int64_t t0 = esp_timer_get_time();
    int64_t deadline = t0 + (int64_t)PET_GROUP_TIMEOUT_MS * 1000;
    uint8_t *new_bufs[4] = {NULL, NULL, NULL, NULL};
    uint32_t new_sizes[4] = {0, 0, 0, 0};
    bool ok = true;

    for (int i = 0; i < 4; i++) {
        int64_t now = esp_timer_get_time();
        if (now >= deadline) {
            ESP_LOGE(TAG, "pet group %d (%s) timeout before frame %d (%d ms limit)",
                     group, base, i, PET_GROUP_TIMEOUT_MS);
            ok = false;
            break;
        }
        int remain_ms = (int)((deadline - now) / 1000);
        int timeout_ms = remain_ms < PET_FILE_TIMEOUT_MS ? remain_ms : PET_FILE_TIMEOUT_MS;
        if (timeout_ms < 1) timeout_ms = 1;

        char fname[24], fpath[96];
        snprintf(fname, sizeof(fname), "%s_%02d.p4i", base, i);
        if (!asset_store_pet_path(fname, fpath, sizeof(fpath))) {
            ESP_LOGE(TAG, "pet path build failed for %s", fname);
            ok = false;
            break;
        }
        uint8_t *buf = NULL;
        size_t sz = 0;
        esp_err_t err = asset_io_load_file(TAG, fpath, PET_MIN_FRAME_BYTES,
                                           PET_MAX_FRAME_BYTES, timeout_ms, &buf, &sz);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "pet frame %s load failed: %s", fpath, esp_err_to_name(err));
            ok = false;
            break;
        }
        s3_hd_p4i_info_t info;
        if (!s3_hd_p4i_info(buf, sz, &info)) {
            ESP_LOGE(TAG, "pet frame %s header/decode invalid (%u B)",
                     fpath, (unsigned)sz);
            heap_caps_free(buf);
            ok = false;
            break;
        }
        new_bufs[i] = buf;
        new_sizes[i] = (uint32_t)sz;
    }

    if (!ok) {
        for (int i = 0; i < 4; i++) {
            if (new_bufs[i]) heap_caps_free(new_bufs[i]);
        }
        clear_cached_frames();
        s_cached_group = group;
        s_retry_after_us = esp_timer_get_time() + PET_RETRY_COOLDOWN_US;
        ESP_LOGW(TAG, "failed to load pet group %d (%s) from LittleFS, static placeholder active",
                 group, base);
        return s_frames;
    }

    clear_cached_frames();
    uint32_t total = 0;
    for (int i = 0; i < 4; i++) {
        s_frame_bufs[i] = new_bufs[i];
        s_frames[i].data = new_bufs[i];
        s_frames[i].size = new_sizes[i];
        total += new_sizes[i];
    }
    s_group_loaded = true;
    s_cached_group = group;
    s_retry_after_us = 0;
    ESP_LOGI(TAG, "pet group %d (%s) loaded: %u B in %lld ms",
             group, base, (unsigned)total,
             (long long)((esp_timer_get_time() - t0) / 1000));
    return s_frames;
}
