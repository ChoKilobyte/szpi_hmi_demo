#pragma once

/*
 * ui_qh_lvtext —— 自绘页的动态中文文本桥
 *
 * 自绘页的静态标签走 ui_bitmap_font（4bpp 小字库，省 Flash）；AirPlay 曲名、
 * 歌手、米家设备名是运行时任意中文，不能预先栅格化。这里把已加载的
 * UI_FONT_18（带 alipuhui20 兜底）的 4bpp 字形直接混合到 P0 画布，
 * 不新建 LVGL 控件，也不额外引入字库素材。
 *
 * 只在固件构建中编译；主机预览 tools/preview_qh_pages.c 不链接本文件，
 * 会自动退回小字库。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 需在 ui_fonts_init() 之后、首次绘制前调用；重复调用安全。 */
void ui_qh_lvtext_register(void);

#ifdef __cplusplus
}
#endif
