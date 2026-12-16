#pragma once

/*
 * als_algorithm —— 灰度样本 → 归一化 → 五点滑动平均 → 分段映射 → 非对称迟滞
 *
 * 只做纯计算：不分配帧缓冲、不写硬件、不投事件。顺序严格按
 * 架构文档《架构_摄像头环境光.md》§6.3：
 *   有效样本入窗 → L_f → B_map → 迟滞（增亮 4%、减亮 5% 且连续两窗）→ 目标
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "als_camera.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ALS_ALGO_MAX_WINDOW 9

/* 归一化端点：设备相关代理量的初始值，不是 lux 标定；真机五档标定后调整。 */
#define ALS_Y_BLACK 8
#define ALS_Y_WHITE 240

/* 窗口样本超过该间隔即作废（文档 §6.4：单调时钟 30s）。 */
#define ALS_ALGO_STALE_US (30LL * 1000 * 1000)

typedef struct {
    float l[ALS_ALGO_MAX_WINDOW];
    int count;
    int pos;
    int64_t last_sample_us;
    int dim_confirm;     /* 连续同向减亮窗口数 */
} als_algo_t;

typedef struct {
    float l;             /* 单帧归一化环境光 0..1 */
    float l_avg;         /* 窗口均值 0..1 */
    int mapped;          /* 分段映射后的背光 %（10..100） */
    int target;          /* 通过迟滞后的目标 %（changed=true 时有效） */
    bool changed;        /* 是否应发布新的自动目标 */
    bool dim_pending;    /* 减亮已确认一窗、等待第二窗 */
} als_algo_result_t;

void als_algo_reset(als_algo_t *ctx);

/*
 * 灰度帧 → 中央 80%×80% 统计（含 2x2 降采样）。
 *
 * buf/buf_len 来自 V4L2 DQBUF；本函数先做完整边界校验，任何 NULL、零长度、
 * 行宽不足、高度不足、尺寸非法都返回 false 且不解引用 buf。调用方据此把
 * 空帧/短帧计入失败并退避。
 *
 * src_w/src_h 为 DMA 采集尺寸（320x240），stride 为每行字节数，
 * factor 为盒式降采样倍数（2 → 输出 160x120 统计网格）。
 * 成功时填充 out->width/height/mean_y/dark_pixels/sat_pixels/total_pixels/valid；
 * timestamp_us/frame_bytes 由采集层填写。
 *
 * 有效帧判定只看结构性校验是否通过：全黑、全白、极暗、极亮都是真实的
 * 环境读数，一律 out->valid=true，并分别经端点钳制映射到最低/最高背光。
 * dark_pixels/sat_pixels 仅作诊断，不参与有效帧判定。
 *
 * 返回 false 表示缓冲区结构性无效（不是“画面全黑”这类内容无效）。
 */
bool als_algo_measure(const uint8_t *buf, size_t buf_len,
                      uint32_t src_w, uint32_t src_h, size_t stride,
                      uint32_t factor, als_frame_t *out);

/* 诊断用：返回帧无效的主因（静态字符串，不参与控制流）。
 * 结构性失败返回 "no_pixels"/"structural"；有效帧返回 "ok"。
 * 内容极暗/极亮不再视为无效，因此没有对应的原因字符串。 */
const char *als_algo_invalid_reason(const als_frame_t *frame);

/* 返回 false 表示该帧无效（不改变窗口/迟滞状态）。 */
bool als_algo_push(als_algo_t *ctx, const als_frame_t *frame,
                   int current_brightness, int64_t now_us,
                   als_algo_result_t *out);

#ifdef __cplusplus
}
#endif
