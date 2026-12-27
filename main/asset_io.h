#pragma once

/*
 * asset_io —— 资源文件的有时限、分块读取工具
 *
 * 资源位于 LittleFS/VFS，启动阶段的加载不能无限阻塞，也不能长时间不让出
 * CPU（否则会饿死 IDLE 任务触发任务看门狗）。这里统一：
 *   - 打开/探测/分配/逐块读取每一步都输出日志与耗时；
 *   - 大小区间校验（文件不存在 / 大小不符直接失败，由调用方走兜底）；
 *   - 分块读取之间检查超时并定期 vTaskDelay(1)，保证有界等待；
 *   - 内存只从 PSRAM 分配，失败返回 ESP_ERR_NO_MEM。
 */

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 探测文件大小并校验 [min_size, max_size]；不读内容。 */
esp_err_t asset_io_probe_file(const char *tag, const char *path,
                              size_t min_size, size_t max_size, int timeout_ms,
                              size_t *out_size);

/* 把整个文件读入 PSRAM（调用方用 heap_caps_free 释放）。
 * 成功时 *out_buf 非空、*out_size 为实际大小。 */
esp_err_t asset_io_load_file(const char *tag, const char *path,
                             size_t min_size, size_t max_size, int timeout_ms,
                             uint8_t **out_buf, size_t *out_size);

/* 把文件内容读入调用方提供的缓冲区，要求大小恰好为 expected_size。 */
esp_err_t asset_io_read_into(const char *tag, const char *path,
                             uint8_t *dst, size_t expected_size, int timeout_ms);

#ifdef __cplusplus
}
#endif
