#include "artwork.h"

#include <inttypes.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "artwork";

/* 典型封面 100–600KB；上限放到 1.5MB，超了直接丢弃（防止异常发送端打爆 PSRAM） */
#define ARTWORK_MAX_BYTES (1536 * 1024)
/* 按 32KB 粒度扩容，切歌时避免每次都 realloc */
#define ARTWORK_GROW_STEP (32 * 1024)

static SemaphoreHandle_t s_lock = NULL;
static uint8_t *s_buf = NULL;
static size_t s_len = 0;
static size_t s_cap = 0;
static uint32_t s_version = 0;

static void artwork_lock_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }
}

esp_err_t artwork_store(const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (len > ARTWORK_MAX_BYTES) {
        ESP_LOGW(TAG, "封面过大（%zu B > %d），丢弃", len, ARTWORK_MAX_BYTES);
        return ESP_ERR_INVALID_SIZE;
    }

    artwork_lock_init();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (len > s_cap) {
        size_t want = (len + ARTWORK_GROW_STEP - 1) / ARTWORK_GROW_STEP * ARTWORK_GROW_STEP;
        uint8_t *nb = heap_caps_malloc(want, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (nb == NULL) {
            nb = heap_caps_malloc(want, MALLOC_CAP_DEFAULT);
        }
        if (nb == NULL) {
            xSemaphoreGive(s_lock);
            ESP_LOGE(TAG, "封面缓冲分配失败（%zu B）", want);
            return ESP_ERR_NO_MEM;
        }
        if (s_buf) {
            heap_caps_free(s_buf);
        }
        s_buf = nb;
        s_cap = want;
    }
    memcpy(s_buf, data, len);
    s_len = len;
    s_version++;
    uint32_t ver = s_version;
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "封面已缓存：%zu B（version %" PRIu32 "，容量 %zu B）", len, ver, s_cap);
    return ESP_OK;
}

const uint8_t *artwork_get(size_t *len, uint32_t *version)
{
    if (len) *len = s_len;
    if (version) *version = s_version;
    return s_len ? s_buf : NULL;
}

esp_err_t artwork_copy(uint8_t *dst, size_t cap, size_t *out_len, uint32_t *version)
{
    if (dst == NULL || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    artwork_lock_init();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t ret = ESP_OK;
    if (s_len == 0) {
        ret = ESP_ERR_NOT_FOUND;
    } else if (s_len > cap) {
        ret = ESP_ERR_INVALID_SIZE;
    } else {
        memcpy(dst, s_buf, s_len);
        if (out_len) *out_len = s_len;
        if (version) *version = s_version;
    }
    xSemaphoreGive(s_lock);
    return ret;
}

void artwork_clear(void)
{
    artwork_lock_init();
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_len = 0;
    s_version++;
    xSemaphoreGive(s_lock);
}
