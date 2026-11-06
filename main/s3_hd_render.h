/*
 * [Input] 320x240 RGB565 帧缓冲（PSRAM）、绘制参数、.p4i 资源。
 * [Output] 与分辨率无关的软件绘制原语：像素/矩形/圆角矩形/椭圆/直线、
 *          5x7 字模、整块拷贝、最近邻缩放、.p4i 贴图。
 * [Pos] HachimoDock（ESP32-P4）渲染内核的 S3 软件实现。
 *       不依赖 PPA / 硬件 JPEG / H.264 / MIPI-DSI / esp_codec_dev，
 *       帧缓冲由调用方（S3 显示层）注入。
 * [Sync] 上游 pet_p4_renderer.c 的绘制原语若变化，同步本文件与自检。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 显示分辨率与整帧字节数（150KB，放 PSRAM）。 */
#define S3_HD_WIDTH    320
#define S3_HD_HEIGHT   240
#define S3_HD_FB_BYTES (S3_HD_WIDTH * S3_HD_HEIGHT * 2)

/* 渲染上下文：帧缓冲 + 尺寸 + 可选裁剪区（右/下为开区间）。
 * stride 以“像素”为单位，允许帧缓冲行距大于 width（面板对齐时用）。 */
typedef struct {
    uint16_t *fb;
    int width;
    int height;
    int stride;
    bool clip_on;
    int clip_x0;
    int clip_y0;
    int clip_x1;
    int clip_y1;
} s3_hd_canvas_t;

/* 绑定帧缓冲。fb 为空、尺寸非法、stride < width 时返回 false。 */
bool s3_hd_canvas_init(s3_hd_canvas_t *c, uint16_t *fb, int width, int height, int stride);
/* 设置裁剪矩形（自动裁剪到画布内）；clear 恢复全画布。 */
void s3_hd_canvas_set_clip(s3_hd_canvas_t *c, int x, int y, int w, int h);
void s3_hd_canvas_clear_clip(s3_hd_canvas_t *c);

/* RGB888 -> RGB565，与上游 rgb565() 一致。 */
static inline uint16_t s3_hd_rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

/* 单像素：put 覆盖，blend 按 alpha 与帧缓冲混合（alpha=0 跳过，255 覆盖）。 */
void s3_hd_put_px(s3_hd_canvas_t *c, int x, int y, uint16_t color);
void s3_hd_blend_px(s3_hd_canvas_t *c, int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t alpha);

/* 不透明图元。半径会自动收敛到 min(w,h)/2，非法尺寸直接忽略。 */
void s3_hd_fill_rect(s3_hd_canvas_t *c, int x, int y, int w, int h, uint16_t color);
void s3_hd_fill_ellipse(s3_hd_canvas_t *c, int cx, int cy, int rx, int ry, uint16_t color);
void s3_hd_fill_round_rect(s3_hd_canvas_t *c, int x, int y, int w, int h, int radius, uint16_t color);
void s3_hd_draw_line(s3_hd_canvas_t *c, int x0, int y0, int x1, int y1, uint16_t color);

/* 半透明图元（alpha 混合，像素只覆盖一次，避免圆角接缝变深）。 */
void s3_hd_blend_rect(s3_hd_canvas_t *c, int x, int y, int w, int h,
                      uint8_t r, uint8_t g, uint8_t b, uint8_t alpha);
void s3_hd_blend_ellipse(s3_hd_canvas_t *c, int cx, int cy, int rx, int ry,
                         uint8_t r, uint8_t g, uint8_t b, uint8_t alpha);
void s3_hd_blend_round_rect(s3_hd_canvas_t *c, int x, int y, int w, int h, int radius,
                            uint8_t r, uint8_t g, uint8_t b, uint8_t alpha);

/* 5x7 ASCII 字模（P4 侧依赖 LVGL 字模的版本未迁入）。
 * 非 ASCII 码点按 '?' 绘制；scale 为整数倍。 */
void s3_hd_draw_glyph5x7(s3_hd_canvas_t *c, int x, int y, char ch, uint16_t color, int scale);
/* 绘制一行文本，返回绘制宽度（像素，不含末尾间距）。 */
int s3_hd_draw_text_5x7(s3_hd_canvas_t *c, const char *text, int x, int y,
                        uint16_t color, int scale);
/* 计算一行文本宽度（像素）。 */
int s3_hd_text_width_5x7(const char *text, int scale);
/* 在 box 内垂直居中绘制；max_px 限制宽度，ellipsis 时以 "..." 截断。
 * 返回本次未绘制完的文本指针（全部画完则指向结尾 '\0'）。 */
const char *s3_hd_draw_text_line_vcenter(s3_hd_canvas_t *c, const char *text,
                                         int x, int box_y, int box_h, int max_px,
                                         uint16_t color, int scale, bool ellipsis);

/* 1:1 整块拷贝（构建期已预缩放的素材用），按目标矩形裁剪。 */
void s3_hd_blit(uint16_t *dst, int dst_w, int dst_h,
                const uint16_t *src, int src_w, int src_h,
                int dx, int dy);

/* 软件最近邻缩放：把 src 全图缩放到目标矩形 (dx,dy,dw,dh)，按 dst 尺寸裁剪。
 * 临界采样取像素中心，放大/缩小均适用；不分配内存、不依赖 PPA。 */
void s3_hd_blit_scaled(uint16_t *dst, int dst_w, int dst_h,
                       const uint16_t *src, int src_w, int src_h,
                       int dx, int dy, int dw, int dh);

/* .p4i（P4I1/P4I2）解码信息：尺寸、RGB565 调色板、逐色调色板 alpha。
 * P4J1（硬件 JPEG 背景）不支持，按失败处理。 */
typedef struct {
    int width;
    int height;
    uint16_t palette[256];
    uint8_t alpha[256];
} s3_hd_p4i_info_t;

/* 只解析头部与调色板，不展开索引。 */
bool s3_hd_p4i_info(const uint8_t *data, size_t size, s3_hd_p4i_info_t *out);
/* 解码到调用方提供的 indices（至少 width*height 字节，建议 PSRAM），
 * 再缩放到 (dx,dy,dw,dh) 合成到画布；dw/dh <= 0 时用素材原始尺寸。 */
bool s3_hd_draw_p4i(s3_hd_canvas_t *c, const uint8_t *data, size_t size,
                    uint8_t *indices, size_t capacity,
                    int dx, int dy, int dw, int dh);

#ifdef __cplusplus
}
#endif
