#pragma once

/*
 * als_camera —— GC0308 DVP 单帧环境光采样适配层
 *
 * 架构文档《架构_摄像头环境光.md》§4.1 / §10.1 的落地：
 *   - 复用 BSP 的 I2C0（esp_video init_sccb=false + 外部 i2c_master_bus_handle_t）
 *   - XCLK 由 LCD_CAM 的 DVP 时钟路径输出，不占用背光 LEDC timer0/channel0
 *   - 只服务于 auto_als_task：初始化、单帧、挂起/断电都串行调用
 *   - 不向外暴露帧指针；统计结果在返回前算完，帧缓冲随即 STREAMOFF + REQBUFS(0)
 *
 * 失败一律返回 esp_err_t，不 abort、不 ESP_ERROR_CHECK；调用方按静默降级处理。
 */

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 采集分辨率：官方 GC0308 QVGA 320x240 Gray8（esp_cam_sensor 格式表内已
 * 验证的 1/2 subsample 灰度路径）。QQVGA 自定义 1/4 subsample 在真机上
 * 帧长度不可信，已不再使用。
 *
 * 统计口径：算法侧对 QVGA 做 2x2 盒式降采样，等价得到 160x120 的统计网格；
 * ALS_CAMERA_WIDTH/HEIGHT 仍表示降采样后的算法口径，不是 DMA 帧宽高。
 */
#define ALS_CAMERA_SRC_WIDTH    320
#define ALS_CAMERA_SRC_HEIGHT   240
#define ALS_CAMERA_DOWNSAMPLE   2
#define ALS_CAMERA_WIDTH        (ALS_CAMERA_SRC_WIDTH / ALS_CAMERA_DOWNSAMPLE)
#define ALS_CAMERA_HEIGHT       (ALS_CAMERA_SRC_HEIGHT / ALS_CAMERA_DOWNSAMPLE)
#define ALS_CAMERA_FRAME_BYTES  (ALS_CAMERA_SRC_WIDTH * ALS_CAMERA_SRC_HEIGHT)

typedef struct {
    bool     valid;             /* 结构性校验通过即为 true（全黑/全白也算有效环境读数） */
    uint16_t width;
    uint16_t height;
    uint32_t frame_bytes;       /* V4L2 bytesused */
    uint32_t mean_y;            /* 中央 80%×80% 灰度均值 0..255 */
    uint32_t dark_pixels;       /* Y < 8 的像素数 */
    uint32_t sat_pixels;        /* Y > 247 的像素数 */
    uint32_t total_pixels;      /* 统计窗口像素数 */
    int64_t  timestamp_us;      /* esp_timer_get_time() */
} als_frame_t;

typedef struct {
    bool     ready;             /* esp_video 已初始化且 fd 已打开 */
    bool     fallback_qvga;     /* 当前固定走 QVGA 采集，恒为 true */
    uint16_t pid;               /* 上电读到的 GC0308 PID，0 表示未读到 */
    uint16_t src_width;         /* DMA 采集宽（320） */
    uint16_t src_height;        /* DMA 采集高（240） */
    uint32_t frames_ok;
    uint32_t frames_bad;
    uint32_t frames_empty;      /* bytesused==0 的空帧计数 */
    uint32_t frames_discard;    /* 为等待 AE 收敛而主动丢弃的准备帧计数 */
    uint32_t timeouts;
    uint32_t errors;
    uint32_t alloc_fail;
    uint32_t reinits;
} als_camera_diag_t;

/* 上电 + 初始化 esp_video + 打开 /dev/video2 + 选择官方 QVGA Gray 格式。
 * 失败时自行清理已申请资源并断电；可重复调用重试。 */
esp_err_t als_camera_init(void);

/* 单帧事务：REQBUFS(2) → QBUF → STREAMON → 每次固定丢弃 8 帧等 AE 收敛 →
 * DQBUF 1 帧 → 校验长度/索引/映射 → 2x2 降采样统计 → STREAMOFF → munmap →
 * REQBUFS(0)。准备帧的 Y 均值会限频打日志，便于确认 AE 收敛过程。
 * 空帧/短帧/NULL 缓冲一律计入失败并重试，绝不解引用；返回时保证无帧指针外流。
 * cancel 非 NULL 时在每次 DQBUF 前检查；熄屏/手动暂停可在 ≤500ms 内中止。 */
esp_err_t als_camera_capture_ex(als_frame_t *out, const volatile bool *cancel);
esp_err_t als_camera_capture(als_frame_t *out);

/* deep=true：停流/释放/关闭 fd/反初始化 esp_video/PWDN 断电。
 * 幂等；任何状态下都可调用。 */
esp_err_t als_camera_suspend(bool deep);

bool als_camera_is_ready(void);
void als_camera_get_diag(als_camera_diag_t *diag);

#ifdef __cplusplus
}
#endif
