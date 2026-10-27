#pragma once

/* ui_fonts —— 中文 18 号 binfont（参考项目视觉体系）加载与查询
 *
 * 字体文件以 target_add_binary_data 嵌入 Flash，运行时用只读内存 lv_fs
 * 驱动交给 LVGL 8.3 的 lv_font_load；不占 SPIFFS 分区，也不改应用分区表。
 * 加载失败时自动退回编译进固件的 font_alipuhui20，UI 不会因缺字体空白。
 */

#include "lvgl.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

LV_FONT_DECLARE(font_alipuhui20);

/* 注册内存文件系统并加载 UI_FONT_18.bin；需在 LVGL 初始化后、建页前调用。
 * 可重复调用，只有第一次真正加载。 */
esp_err_t ui_fonts_init(void);

/* 18 号中文字体（带 alipuhui20 兜底：参考字库缺 % - ° · › 等标点时自动回退）。 */
const lv_font_t *ui_font_cn(void);

#ifdef __cplusplus
}
#endif
