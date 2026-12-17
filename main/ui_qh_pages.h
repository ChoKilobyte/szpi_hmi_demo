#pragma once

/*
 * ui_qh_pages —— 青花瓷三张全屏功能页（音乐 / 快捷控制 / 米家）
 *
 * 纯绘制 + 命中测试，不依赖 LVGL/ESP-IDF：输入一块 s3_hd_canvas_t 与只读
 * 展示状态，输出像素；触摸命中由 ui_hd_home 转成 intent。这样既保证 P0
 * 自绘内核唯一，也能用 tools/preview_qh_pages.c 在主机上逐页出图核对。
 */

#include <stdbool.h>
#include <stdint.h>

#include "s3_hd_render.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UI_QH_PAGE_HOME = 0,
    UI_QH_PAGE_MUSIC,
    UI_QH_PAGE_QUICK,
    UI_QH_PAGE_MIJIA,
    UI_QH_PAGE_COUNT,
} ui_qh_page_t;

#define UI_QH_DEV_ROWS 3
#define UI_QH_NAME_MAX 64
#define UI_QH_TYPE_MAX 16

typedef struct {
    bool present;
    bool power_known;
    bool power;
    bool pending;
    int slot;                       /* home_model 行号，命令用 */
    uint32_t generation;            /* 命令绑定快照代际 */
    char name[UI_QH_NAME_MAX];
    char type[UI_QH_TYPE_MAX];
} ui_qh_device_t;

typedef struct {
    bool online;                    /* Wi-Fi 在线 */
    bool home_valid;
    bool mqtt_online;
    bool bridge_online;
    bool stale;                     /* >180s 无快照 / bridge 离线 */
    bool cmd_pending;               /* 全局一条在途 */
    int64_t bridge_age_ms;

    bool airplay_active;
    bool playing;
    char track[48];
    char artist[48];
    int pos_sec;
    int dur_sec;

    int volume;                     /* 0..100 本机音量 */
    int brightness;                 /* 10..100 背光 */
    uint8_t dragging;               /* 0 无 / 1 亮度 / 2 音量，仅滑条光晕 */
    bool auto_on;
    bool auto_available;
    bool auto_rotate;
    int rotation;                   /* 当前显示方向：0 / 180 */
    char ambient[32];               /* “环境光 320 lx” / “环境光未知” */

    int rows;                       /* 仅实际可控（present && power_known） */
    ui_qh_device_t dev[UI_QH_DEV_ROWS];
} ui_qh_state_t;

/* 绘制整页（含 304×48 白瓷题签）；xoff 仅用于 12px 入场位移动效。
 * 固件侧可把静态层预渲染到单独背景帧缓冲，只对脏区贴背景 + 重绘动态层；
 * 下面两个接口就是该拆分，ui_qh_pages_render 仍等价于静态层 + 动态层。 */
void ui_qh_pages_render(s3_hd_canvas_t *c, ui_qh_page_t page,
                        const ui_qh_state_t *st, int xoff);
void ui_qh_pages_render_bg(s3_hd_canvas_t *c, ui_qh_page_t page,
                           int rows, int xoff);
void ui_qh_pages_render_fg(s3_hd_canvas_t *c, ui_qh_page_t page,
                           const ui_qh_state_t *st, int xoff);

typedef enum {
    UI_QH_TAP_NONE = 0,
    UI_QH_TAP_BACK,
    UI_QH_TAP_MUSIC_PREV,
    UI_QH_TAP_MUSIC_PLAY,
    UI_QH_TAP_MUSIC_NEXT,
    UI_QH_TAP_AUTO,
    UI_QH_TAP_ROTATE,
    UI_QH_TAP_AUTO_ROTATE,
    UI_QH_TAP_MIJIA_SWITCH,
} ui_qh_tap_t;

typedef struct {
    ui_qh_tap_t action;
    int row;                        /* MIJIA_SWITCH 的行号 */
} ui_qh_hit_t;

/* 命中测试：不含滑条（滑条需支持按下/拖动/松开三段，单独接口）。 */
ui_qh_hit_t ui_qh_pages_hit(ui_qh_page_t page, int x, int y);

typedef enum {
    UI_QH_SLIDER_NONE = 0,
    UI_QH_SLIDER_BRIGHTNESS,
    UI_QH_SLIDER_VOLUME,
} ui_qh_slider_t;

ui_qh_slider_t ui_qh_pages_slider_hit(ui_qh_page_t page, int x, int y);
int ui_qh_pages_slider_value(ui_qh_page_t page, ui_qh_slider_t slider, int x);

#ifdef __cplusplus
}
#endif
