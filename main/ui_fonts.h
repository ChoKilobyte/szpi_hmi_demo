#pragma once

/* ui_fonts —— 中文 18 号 binfont 从 LittleFS 加载与查询
 *
 * UI_FONT_18.bin 存放在内部 Flash LittleFS 的当前活动资源 bank 中，经 VFS
 * 文件句柄驱动的 lv_fs 交给 LVGL 8.3 的 lv_font_load；字形/元数据驻留 RAM，
 * 加载失败退回编译进固件的小字符集 20 号兜底字库（font_alipuhui20）。
 */

#include "lvgl.h"
#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

LV_FONT_DECLARE(font_alipuhui20);

/* 注册 LVGL 文件系统驱动并加载当前 bank 的 UI_FONT_18.bin；需在 LittleFS
 * 挂载（asset_store_init）之后、建页前调用。可重复调用，只有第一次真正加载。 */
esp_err_t ui_fonts_init(void);

/* 18 号中文字体（带小字符集 20 号字库兜底）。 */
const lv_font_t *ui_font_cn(void);

/* 18 号字库是否确实来自 LittleFS（false 表示当前处于小字库降级态）。 */
bool ui_fonts_from_littlefs(void);

#ifdef __cplusplus
}
#endif
