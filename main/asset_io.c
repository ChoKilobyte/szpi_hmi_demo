#include "asset_io.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define IO_CHUNK_BYTES      4096
#define IO_YIELD_INTERVAL_US 4000
#define IO_PROGRESS_BYTES   (256 * 1024)

static int64_t elapsed_ms(int64_t t0_us)
{
    return (esp_timer_get_time() - t0_us) / 1000;
}

static void maybe_yield(int64_t *last_yield_us)
{
    int64_t now = esp_timer_get_time();
    if (now - *last_yield_us >= IO_YIELD_INTERVAL_US) {
        *last_yield_us = now;
        vTaskDelay(1); /* 让 IDLE 喂狗，避免长读取触发任务看门狗 */
    }
}

esp_err_t asset_io_probe_file(const char *tag, const char *path,
                              size_t min_size, size_t max_size, int timeout_ms,
                              size_t *out_size)
{
    if (!tag || !path || !out_size || min_size > max_size) return ESP_ERR_INVALID_ARG;
    int64_t t0 = esp_timer_get_time();
    ESP_LOGI(tag, "probe %s", path);

    errno = 0;
    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGE(tag, "open %s failed: errno=%d (%s)", path, errno, strerror(errno));
        return ESP_ERR_NOT_FOUND;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        ESP_LOGE(tag, "seek end %s failed: errno=%d", path, errno);
        fclose(f);
        return ESP_FAIL;
    }
    long sz = ftell(f);
    fclose(f);
    if (sz < 0) {
        ESP_LOGE(tag, "tell %s failed", path);
        return ESP_FAIL;
    }
    if ((size_t)sz < min_size || (size_t)sz > max_size) {
        ESP_LOGE(tag, "size mismatch %s: got %ld B, expected [%u, %u] B",
                 path, sz, (unsigned)min_size, (unsigned)max_size);
        return ESP_ERR_INVALID_SIZE;
    }
    if (elapsed_ms(t0) > timeout_ms) {
        ESP_LOGE(tag, "probe %s timeout after %lld ms (limit %d ms)",
                 path, (long long)elapsed_ms(t0), timeout_ms);
        return ESP_ERR_TIMEOUT;
    }
    *out_size = (size_t)sz;
    ESP_LOGI(tag, "probe %s OK: %u B (%lld ms)", path, (unsigned)sz,
             (long long)elapsed_ms(t0));
    return ESP_OK;
}

static esp_err_t read_buf_bound(const char *tag, const char *path, FILE *f,
                                uint8_t *dst, size_t size, int timeout_ms,
                                int64_t t0)
{
    size_t off = 0;
    int64_t last_yield = esp_timer_get_time();
    int64_t last_progress = last_yield;

    while (off < size) {
        if (elapsed_ms(t0) > timeout_ms) {
            ESP_LOGE(tag, "read timeout %s at %u/%u B after %lld ms (limit %d ms)",
                     path, (unsigned)off, (unsigned)size,
                     (long long)elapsed_ms(t0), timeout_ms);
            return ESP_ERR_TIMEOUT;
        }
        size_t want = size - off;
        if (want > IO_CHUNK_BYTES) want = IO_CHUNK_BYTES;
        errno = 0;
        size_t n = fread(dst + off, 1, want, f);
        if (n == 0) {
            ESP_LOGE(tag, "read %s failed at %u/%u B: ferror=%d feof=%d errno=%d",
                     path, (unsigned)off, (unsigned)size, ferror(f), feof(f), errno);
            return ESP_FAIL;
        }
        off += n;
        maybe_yield(&last_yield);

        int64_t now = esp_timer_get_time();
        if (off == size || now - last_progress >= 200 * 1000) {
            last_progress = now;
            ESP_LOGI(tag, "read %s: %u/%u B (%lld ms)", path,
                     (unsigned)off, (unsigned)size, (long long)elapsed_ms(t0));
        }
    }
    if (ferror(f)) {
        ESP_LOGE(tag, "read %s error flag set after %u B", path, (unsigned)size);
        return ESP_FAIL;
    }
    if (elapsed_ms(t0) > timeout_ms) {
        ESP_LOGE(tag, "read %s exceeded timeout after %lld ms (limit %d ms)",
                 path, (long long)elapsed_ms(t0), timeout_ms);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t asset_io_load_file(const char *tag, const char *path,
                             size_t min_size, size_t max_size, int timeout_ms,
                             uint8_t **out_buf, size_t *out_size)
{
    if (!tag || !path || !out_buf || !out_size || min_size > max_size) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_buf = NULL;
    *out_size = 0;

    int64_t t0 = esp_timer_get_time();
    ESP_LOGI(tag, "load %s (limit %d ms)", path, timeout_ms);
    errno = 0;
    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGE(tag, "open %s failed: errno=%d (%s)", path, errno, strerror(errno));
        return ESP_ERR_NOT_FOUND;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        ESP_LOGE(tag, "seek end %s failed: errno=%d", path, errno);
        fclose(f);
        return ESP_FAIL;
    }
    long sz = ftell(f);
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) {
        ESP_LOGE(tag, "size/rewind %s failed: sz=%ld errno=%d", path, sz, errno);
        fclose(f);
        return ESP_FAIL;
    }
    if ((size_t)sz < min_size || (size_t)sz > max_size) {
        ESP_LOGE(tag, "size mismatch %s: got %ld B, expected [%u, %u] B",
                 path, sz, (unsigned)min_size, (unsigned)max_size);
        fclose(f);
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t *buf = heap_caps_malloc((size_t)sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        ESP_LOGE(tag, "PSRAM alloc failed for %s: %u B (free=%u largest=%u)",
                 path, (unsigned)sz,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        fclose(f);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = read_buf_bound(tag, path, f, buf, (size_t)sz, timeout_ms, t0);
    fclose(f);
    if (err != ESP_OK) {
        heap_caps_free(buf);
        return err;
    }
    ESP_LOGI(tag, "loaded %s: %u B in %lld ms", path, (unsigned)sz,
             (long long)elapsed_ms(t0));
    *out_buf = buf;
    *out_size = (size_t)sz;
    return ESP_OK;
}

esp_err_t asset_io_read_into(const char *tag, const char *path,
                             uint8_t *dst, size_t expected_size, int timeout_ms)
{
    if (!tag || !path || !dst || expected_size == 0) return ESP_ERR_INVALID_ARG;
    int64_t t0 = esp_timer_get_time();
    errno = 0;
    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGE(tag, "open %s failed: errno=%d (%s)", path, errno, strerror(errno));
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(tag, "read %s: %u B", path, (unsigned)expected_size);
    esp_err_t err = read_buf_bound(tag, path, f, dst, expected_size, timeout_ms, t0);
    fclose(f);
    if (err == ESP_OK) {
        ESP_LOGI(tag, "read %s OK in %lld ms", path, (long long)elapsed_ms(t0));
    }
    return err;
}
