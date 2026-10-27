#pragma once

/*
 * artwork —— 最近一张封面图（原始 JPEG/PNG 字节）的 PSRAM 缓冲
 *
 * AirPlay 的 SET_PARAMETER 里，封面是一整块 image/jpeg（或 png）body。
 * 上游只置了一个 has_artwork 标志，字节随即随请求缓冲释放；这里在事件
 * 回调里同步复制一份到 PSRAM，供主工程按需取走解码。
 *
 * 只在 AirPlay 组件内部使用（main 通过 airplay_esp32_copy_artwork() 读取）。
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/* 复制一张完整封面（线程安全；覆盖上一张）。超过 cap 返回 ESP_ERR_NO_MEM。 */
esp_err_t artwork_store(const uint8_t *data, size_t len);

/* 取最近一张封面：返回指针/长度；version 每次更新自增（用于去重）。 */
const uint8_t *artwork_get(size_t *len, uint32_t *version);

/* 拷贝到调用方缓冲（不暴露内部指针的用法，避免并发释放） */
esp_err_t artwork_copy(uint8_t *dst, size_t cap, size_t *out_len, uint32_t *version);

void artwork_clear(void);
