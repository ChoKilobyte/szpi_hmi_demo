#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "linux/videodev2.h"

#include "esp_cam_ctlr_dvp.h"
#include "esp_video_init.h"
#include "esp_video_ioctl.h"

#include "esp32_s3_szp.h"
#include "als_algorithm.h"
#include "als_camera.h"

static const char *TAG = "als_camera";

#define ALS_VIDEO_DEV       "/dev/video2"   /* ESP_VIDEO_DVP_DEVICE_ID = 2 */
#define ALS_BUFFER_COUNT    2
/* GC0308 内置 AE 在每次 STREAMON 后都要重新收敛。只丢 2 帧时自动曝光还没
 * 稳定，取到的往往是过曝白帧（真机 mean_y≈252、饱和 96%+），因此每次事务
 * 都固定丢弃足够的准备帧。20fps 下 8 帧约 400ms，仍远小于事务上限。 */
#define ALS_DISCARD_FRAMES  8               /* 每次 STREAMON 后的 AE 预热帧 */
#define ALS_DISCARD_LOG_MIN_US (200 * 1000) /* 准备帧 Y 均值日志限频 200ms */
#define ALS_DQBUF_TIMEOUT   (500 * 1000)    /* 单次 DQBUF 500ms */
#define ALS_CAPTURE_DEADLINE (1500 * 1000)  /* 整次事务上限 */

/* 一帧事务内连续坏帧上限：达到后立即结束本次采集，交给上层退避。 */
#define ALS_MAX_BAD_FRAMES  4

static int s_fd = -1;
static bool s_inited = false;
static als_camera_diag_t s_diag;

static uint32_t s_stride = ALS_CAMERA_SRC_WIDTH;
static int64_t s_last_discard_log_us; /* 准备帧 Y 均值日志限频 */
static uint32_t s_invalid_frames;    /* 取到帧但内容无效的累计次数（仅用于限频日志） */

static void camera_power_off(void)
{
    dvp_pwdn(1);
}

/* esp_cam_sensor 的 DVP 内部任务默认是 configMAX_PRIORITIES-2，会压过 Core1 上
 * 优先级 9 的音频播放任务。摄像头只做低频灰度统计，把它降到音频和 LVGL 之下；
 * SMP 构建下同时固定到 Core1，音频/播放仍然优先。 */
static void camera_tame_dvp_task(void)
{
    TaskHandle_t dvp = xTaskGetHandle("dvp_task");
    if (!dvp) {
        return;
    }
    vTaskPrioritySet(dvp, 3);
#if (configNUMBER_OF_CORES > 1) && (configUSE_CORE_AFFINITY == 1)
    vTaskCoreAffinitySet(dvp, (UBaseType_t)(1U << 1));
#endif
    ESP_LOGI(TAG, "dvp_task 降优先级到 3（低于音频 9 与 LVGL 4）");
}

static esp_err_t camera_read_pid(uint16_t *pid)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_bus();
    if (!bus || !pid) {
        return ESP_ERR_INVALID_ARG;
    }

    i2c_master_dev_handle_t dev = NULL;
    esp_err_t err = bsp_i2c_add_device(BSP_CAM_SCCB_ADDR, &dev);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t reg = BSP_CAM_PID_REG;
    uint8_t val = 0;
    err = i2c_master_transmit_receive(dev, &reg, 1, &val, 1, 100);
    i2c_master_bus_rm_device(dev);
    if (err == ESP_OK) {
        *pid = val;
    }
    return err;
}

static esp_err_t camera_deinit_video(void)
{
    if (!s_inited) {
        return ESP_OK;
    }

    esp_err_t err = esp_video_deinit_with_flags(ESP_VIDEO_INIT_FLAGS_DVP);
    if (err == ESP_OK) {
        s_inited = false;
    } else {
        /* 保留 s_inited：下次只重试释放，绝不在半初始化状态上二次 esp_video_init。 */
        ESP_LOGW(TAG, "esp_video deinit: %s（保留初始化状态，稍后重试）",
                 esp_err_to_name(err));
    }
    return err;
}

static void camera_release(void)
{
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    s_diag.ready = false;
    (void)camera_deinit_video();
}

/* 选择 esp_cam_sensor 官方格式表中的 QVGA 320x240 Gray8。
 *
 * 不再派生 160x120 自定义格式：真机日志里的 “160x120 size=0” 是
 * VIDIOC_G_FMT 的 sizeimage 未被 esp_video 回填（esp_video_config_buffer
 * 只写宽/高/像素格式），并非真的空帧；继续用这个字段做硬断言会把格式
 * 判死并反复 init/deinit 半配置的 DVP。这里直接用官方已验证的 QVGA 表，
 * 由算法侧 2x2 降采样到 160x120 统计。 */
static esp_err_t camera_select_qvga_format(int fd)
{
    struct v4l2_sensor_format_enum fmt_enum = {0};
    const esp_cam_sensor_format_t *base = NULL;

    for (uint32_t i = 0; i < 32; i++) {
        memset(&fmt_enum, 0, sizeof(fmt_enum));
        fmt_enum.index = i;
        if (ioctl(fd, VIDIOC_ENUM_SENSOR_FMT, &fmt_enum) != 0) {
            break;
        }
        const esp_cam_sensor_format_t *f = &fmt_enum.format;
        if (f->format == ESP_CAM_SENSOR_PIXFORMAT_GRAYSCALE &&
                f->width == ALS_CAMERA_SRC_WIDTH &&
                f->height == ALS_CAMERA_SRC_HEIGHT) {
            base = f;
            break;
        }
    }
    if (!base) {
        ESP_LOGW(TAG, "官方 QVGA Gray 格式未找到（自动亮度降级）");
        return ESP_ERR_NOT_FOUND;
    }

    if (ioctl(fd, VIDIOC_S_SENSOR_FMT, base) != 0) {
        ESP_LOGW(TAG, "VIDIOC_S_SENSOR_FMT(QVGA) failed: errno=%d", errno);
        return ESP_FAIL;
    }

    struct v4l2_format fmt = {0};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_G_FMT, &fmt) != 0) {
        ESP_LOGW(TAG, "VIDIOC_G_FMT failed: errno=%d", errno);
        return ESP_FAIL;
    }
    if (fmt.fmt.pix.width != ALS_CAMERA_SRC_WIDTH ||
            fmt.fmt.pix.height != ALS_CAMERA_SRC_HEIGHT ||
            fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_GREY) {
        ESP_LOGW(TAG, "回读格式不符: %ux%u fmt=" V4L2_FMT_STR,
                 fmt.fmt.pix.width, fmt.fmt.pix.height,
                 V4L2_FMT_STR_ARG(fmt.fmt.pix.pixelformat));
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* G_FMT 的 sizeimage 由 esp_video 保持为 0；按实际像素数补齐后再
     * VIDIOC_S_FMT，使 stream->format 与 DVP 实际缓冲长度一致。真正取帧时
     * 仍以 DQBUF 的 bytesused 严格校验，不信任这里的回读值。 */
    fmt.fmt.pix.sizeimage = ALS_CAMERA_FRAME_BYTES;
    fmt.fmt.pix.bytesperline = ALS_CAMERA_SRC_WIDTH;
    if (ioctl(fd, VIDIOC_S_FMT, &fmt) != 0) {
        ESP_LOGW(TAG, "VIDIOC_S_FMT(QVGA) failed: errno=%d", errno);
        return ESP_FAIL;
    }

    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_G_FMT, &fmt) != 0) {
        ESP_LOGW(TAG, "VIDIOC_G_FMT 复核失败: errno=%d", errno);
        return ESP_FAIL;
    }
    if (fmt.fmt.pix.width != ALS_CAMERA_SRC_WIDTH ||
            fmt.fmt.pix.height != ALS_CAMERA_SRC_HEIGHT ||
            fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_GREY ||
            fmt.fmt.pix.sizeimage != ALS_CAMERA_FRAME_BYTES) {
        ESP_LOGW(TAG, "QVGA 复核不符: %ux%u size=%u fmt=" V4L2_FMT_STR,
                 fmt.fmt.pix.width, fmt.fmt.pix.height,
                 (unsigned)fmt.fmt.pix.sizeimage,
                 V4L2_FMT_STR_ARG(fmt.fmt.pix.pixelformat));
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* Gray8 按包紧的 320B/行使用，帧长严格 76800B。 */
    s_stride = ALS_CAMERA_SRC_WIDTH;
    s_diag.src_width = ALS_CAMERA_SRC_WIDTH;
    s_diag.src_height = ALS_CAMERA_SRC_HEIGHT;
    s_diag.fallback_qvga = true;

    struct timeval tv = { .tv_sec = 0, .tv_usec = ALS_DQBUF_TIMEOUT };
    if (ioctl(fd, VIDIOC_S_DQBUF_TIMEOUT, &tv) != 0) {
        ESP_LOGW(TAG, "设置 DQBUF 超时失败: errno=%d", errno);
    }

    ESP_LOGI(TAG, "QVGA Gray 格式就绪: %ux%u, %u B/帧, %ux 降采样 -> %ux%u 统计",
             fmt.fmt.pix.width, fmt.fmt.pix.height,
             (unsigned)ALS_CAMERA_FRAME_BYTES, (unsigned)ALS_CAMERA_DOWNSAMPLE,
             (unsigned)ALS_CAMERA_WIDTH, (unsigned)ALS_CAMERA_HEIGHT);
    return ESP_OK;
}

esp_err_t als_camera_init(void)
{
    if (s_inited && s_fd >= 0) {
        return ESP_OK;
    }

    esp_err_t err = ESP_OK;

    /* 半挂起态（esp_video 已初始化、fd 已关）：先释放；deinit 失败就保持
     * 原状等待下次重试，绝不对已初始化的 DVP 再调用一次 esp_video_init。 */
    if (s_inited) {
        err = camera_deinit_video();
        if (err != ESP_OK) {
            camera_power_off();
            return err;
        }
    }
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    s_diag.ready = false;

    camera_power_off();
    vTaskDelay(pdMS_TO_TICKS(20));
    dvp_pwdn(0);
    vTaskDelay(pdMS_TO_TICKS(30));

    const esp_video_init_dvp_config_t dvp_cfg = {
        .sccb_config = {
            .init_sccb = false,                 /* 复用 BSP 的 I2C0 */
            .i2c_handle = bsp_i2c_get_bus(),
            .freq = 100000,
        },
        .reset_pin = GPIO_NUM_NC,
        .pwdn_pin = GPIO_NUM_NC,                /* 电源由 PCA9557/DVP_PWDN 控制 */
        .dvp_pin = {
            .data_width = CAM_CTLR_DATA_WIDTH_8,
            .data_io = {
                BSP_CAM_D0, BSP_CAM_D1, BSP_CAM_D2, BSP_CAM_D3,
                BSP_CAM_D4, BSP_CAM_D5, BSP_CAM_D6, BSP_CAM_D7,
            },
            .vsync_io = BSP_CAM_VSYNC,
            .de_io = BSP_CAM_HREF,
            .pclk_io = BSP_CAM_PCLK,
            .xclk_io = BSP_CAM_XCLK,
        },
        .xclk_freq = 20000000,
    };
    const esp_video_init_config_t cfg = { .dvp = &dvp_cfg };

    err = esp_video_init_with_flags(&cfg, ESP_VIDEO_INIT_FLAGS_DVP);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_video DVP 初始化失败: %s（自动亮度降级）", esp_err_to_name(err));
        camera_power_off();
        return err;
    }
    s_inited = true;

    /* PID 复读放在 esp_video 初始化之后：此时 XCLK 已由 LCD_CAM 输出，
     * 传感器 SCCB 才可靠。esp_video 的 detect 已经匹配过 PID，这里只做诊断，
     * 复读失败不阻断自动亮度。 */
    uint16_t pid = 0;
    if (camera_read_pid(&pid) == ESP_OK) {
        s_diag.pid = pid;
        ESP_LOGI(TAG, "GC0308 PID=0x%02x", pid);
    } else {
        ESP_LOGD(TAG, "GC0308 PID 复读失败（esp_video detect 已通过）");
    }

    camera_tame_dvp_task();

    int fd = open(ALS_VIDEO_DEV, O_RDONLY);
    if (fd < 0) {
        ESP_LOGW(TAG, "打开 %s 失败: errno=%d", ALS_VIDEO_DEV, errno);
        camera_release();
        camera_power_off();
        return ESP_FAIL;
    }
    s_fd = fd;

    err = camera_select_qvga_format(fd);
    if (err != ESP_OK) {
        camera_release();
        camera_power_off();
        return err;
    }

    s_diag.reinits++;
    s_diag.ready = true;
    return ESP_OK;
}

esp_err_t als_camera_capture_ex(als_frame_t *out, const volatile bool *cancel)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->width = ALS_CAMERA_WIDTH;
    out->height = ALS_CAMERA_HEIGHT;

    if (!s_inited || s_fd < 0) {
        return ESP_ERR_INVALID_STATE;
    }

    const enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    struct v4l2_requestbuffers req = {
        .count = ALS_BUFFER_COUNT,
        .type = type,
        .memory = V4L2_MEMORY_MMAP,
    };
    if (ioctl(s_fd, VIDIOC_REQBUFS, &req) != 0 || req.count < 1) {
        s_diag.alloc_fail++;
        s_diag.errors++;
        return ESP_ERR_NO_MEM;   /* 缓冲分配失败：不回退内部 RAM */
    }

    void *map[ALS_BUFFER_COUNT] = {0};
    size_t map_len[ALS_BUFFER_COUNT] = {0};
    esp_err_t result = ESP_FAIL;
    int mapped = 0;
    bool stream_on = false;
    bool saw_structural_bad = false;

    for (uint32_t i = 0; i < req.count && i < ALS_BUFFER_COUNT; i++) {
        struct v4l2_buffer b = { .type = type, .memory = V4L2_MEMORY_MMAP, .index = i };
        if (ioctl(s_fd, VIDIOC_QUERYBUF, &b) != 0 || b.length < ALS_CAMERA_FRAME_BYTES) {
            /* 缓冲长度小于一帧：绝不能 mmap 后当整帧统计。 */
            ESP_LOGW(TAG, "QUERYBUF 长度异常: len=%u need=%u",
                     (unsigned)b.length, (unsigned)ALS_CAMERA_FRAME_BYTES);
            result = ESP_ERR_INVALID_SIZE;
            goto cleanup;
        }
        void *p = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, s_fd, b.m.offset);
        if (p == MAP_FAILED || p == NULL) {
            s_diag.alloc_fail++;
            result = ESP_ERR_NO_MEM;
            goto cleanup;
        }
        map[i] = p;
        map_len[i] = b.length;
        mapped++;
        if (ioctl(s_fd, VIDIOC_QBUF, &b) != 0) {
            result = ESP_FAIL;
            goto cleanup;
        }
    }

    if (ioctl(s_fd, VIDIOC_STREAMON, &type) != 0) {
        result = ESP_FAIL;
        goto cleanup;
    }
    stream_on = true;

    {
        /* 无论初始化还是稳态事务，每次 STREAMON 都重新预热 AE。 */
        int discard_left = ALS_DISCARD_FRAMES;
        int discarded = 0;
        int bad_run = 0;
        int64_t deadline = esp_timer_get_time() + ALS_CAPTURE_DEADLINE;

        for (;;) {
            if (cancel && *cancel) {
                result = ESP_ERR_INVALID_STATE;
                break;
            }
            if (esp_timer_get_time() > deadline) {
                s_diag.timeouts++;
                result = saw_structural_bad ? ESP_ERR_INVALID_SIZE : ESP_ERR_TIMEOUT;
                break;
            }

            struct v4l2_buffer b = { .type = type, .memory = V4L2_MEMORY_MMAP };
            if (ioctl(s_fd, VIDIOC_DQBUF, &b) != 0) {
                s_diag.timeouts++;
                result = (errno == EAGAIN) ? ESP_ERR_TIMEOUT : ESP_FAIL;
                break;
            }

            /* 先校验索引再索引 map[]；任何空帧/短帧/未知索引都不得解引用。 */
            const bool idx_ok = (b.index < req.count) && (b.index < ALS_BUFFER_COUNT);
            if (!idx_ok) {
                s_diag.frames_bad++;
                result = ESP_FAIL;
                break;      /* 非法索引无法安全 QBUF，直接结束本次事务 */
            }

            const bool done = (b.flags & V4L2_BUF_FLAG_DONE) &&
                              !(b.flags & V4L2_BUF_FLAG_ERROR);
            const bool empty = (b.bytesused == 0);
            const bool len_ok = (b.bytesused == ALS_CAMERA_FRAME_BYTES) &&
                                (b.bytesused <= map_len[b.index]);
            const bool buf_ok = (map[b.index] != NULL) &&
                                (map_len[b.index] >= ALS_CAMERA_FRAME_BYTES);

            if (!done || empty || !len_ok || !buf_ok) {
                s_diag.frames_bad++;
                if (empty) {
                    s_diag.frames_empty++;
                }
                if (empty || !len_ok || !buf_ok) {
                    saw_structural_bad = true;
                }
                ESP_LOGW(TAG, "丢弃无效帧: idx=%u len=%u flags=0x%x map=%p/%u",
                         (unsigned)b.index, (unsigned)b.bytesused,
                         (unsigned)b.flags, map[b.index],
                         (unsigned)map_len[b.index]);

                if (ioctl(s_fd, VIDIOC_QBUF, &b) != 0) {
                    result = ESP_FAIL;
                    break;
                }
                /* 结构坏帧没有可信的 AE 反馈，不冲抵预热帧数。 */
                if (++bad_run >= ALS_MAX_BAD_FRAMES) {
                    result = saw_structural_bad ? ESP_ERR_INVALID_SIZE : ESP_FAIL;
                    break;
                }
                continue;
            }

            const uint8_t *buf = map[b.index];
            const bool geo_ok = (s_stride >= ALS_CAMERA_SRC_WIDTH) &&
                                (s_stride <= map_len[b.index]) &&
                                ((size_t)ALS_CAMERA_SRC_HEIGHT <= map_len[b.index] / s_stride);
            if (!geo_ok) {
                /* 长度/行宽/映射不自洽：结构失败，计入退避，不做任何像素访问。 */
                s_diag.frames_bad++;
                ioctl(s_fd, VIDIOC_QBUF, &b);
                result = ESP_ERR_INVALID_SIZE;
                break;
            }

            if (discard_left > 0) {
                als_frame_t probe = {0};
                if (!als_algo_measure(buf, b.bytesused, ALS_CAMERA_SRC_WIDTH,
                                      ALS_CAMERA_SRC_HEIGHT, s_stride,
                                      ALS_CAMERA_DOWNSAMPLE, &probe)) {
                    s_diag.frames_bad++;
                    ioctl(s_fd, VIDIOC_QBUF, &b);
                    result = ESP_ERR_INVALID_SIZE;
                    break;
                }

                discard_left--;
                discarded++;
                bad_run = 0;
                s_diag.frames_discard++;

                /* 首帧/末帧必打，其余按 200ms 限频，既能看 AE 收敛又不会刷屏。 */
                const int64_t now = esp_timer_get_time();
                if (discarded == 1 || discard_left == 0 ||
                        now - s_last_discard_log_us >= ALS_DISCARD_LOG_MIN_US) {
                    s_last_discard_log_us = now;
                    const uint32_t total = probe.total_pixels;
                    ESP_LOGI(TAG, "丢弃准备帧 %d/%d: mean_y=%u dark=%u/%u(%.1f%%) "
                             "sat=%u/%u(%.1f%%) valid=%d",
                             discarded, ALS_DISCARD_FRAMES, (unsigned)probe.mean_y,
                             (unsigned)probe.dark_pixels, (unsigned)total,
                             total ? (100.0f * (float)probe.dark_pixels / (float)total) : 0.0f,
                             (unsigned)probe.sat_pixels, (unsigned)total,
                             total ? (100.0f * (float)probe.sat_pixels / (float)total) : 0.0f,
                             probe.valid ? 1 : 0);
                }
                ioctl(s_fd, VIDIOC_QBUF, &b);
                continue;
            }

            if (!als_algo_measure(buf, b.bytesused, ALS_CAMERA_SRC_WIDTH,
                                  ALS_CAMERA_SRC_HEIGHT, s_stride,
                                  ALS_CAMERA_DOWNSAMPLE, out)) {
                /* 长度/行宽/映射不自洽：结构失败，计入退避，不做任何像素访问。 */
                s_diag.frames_bad++;
                ioctl(s_fd, VIDIOC_QBUF, &b);
                result = ESP_ERR_INVALID_SIZE;
                break;
            }

            out->frame_bytes = b.bytesused;
            out->timestamp_us = esp_timer_get_time();
            ioctl(s_fd, VIDIOC_QBUF, &b);

            if (out->valid) {
                s_diag.frames_ok++;
                result = ESP_OK;
                ESP_LOGD(TAG, "AE 预热完成: 丢弃 %d 帧后 mean_y=%u", discarded,
                         (unsigned)out->mean_y);
            } else {
                s_diag.frames_bad++;
                result = ESP_ERR_INVALID_RESPONSE;
                /* 与 auto_als 侧同样的限频：每 10 次无效内容最多打 1 条。 */
                if ((++s_invalid_frames % 10U) == 1U) {
                    const uint32_t total = out->total_pixels;
                    ESP_LOGI(TAG, "取到帧但内容无效 #%u: mean_y=%u dark=%u/%u(%.1f%%) "
                             "sat=%u/%u(%.1f%%) invalid=%s",
                             (unsigned)s_invalid_frames, (unsigned)out->mean_y,
                             (unsigned)out->dark_pixels, (unsigned)total,
                             total ? (100.0f * (float)out->dark_pixels / (float)total) : 0.0f,
                             (unsigned)out->sat_pixels, (unsigned)total,
                             total ? (100.0f * (float)out->sat_pixels / (float)total) : 0.0f,
                             als_algo_invalid_reason(out));
                }
            }
            break;
        }
    }

cleanup:
    if (stream_on) {
        ioctl(s_fd, VIDIOC_STREAMOFF, &type);
    }
    for (int i = 0; i < mapped; i++) {
        if (map[i] && map[i] != MAP_FAILED) {
            munmap(map[i], map_len[i]);
        }
    }
    struct v4l2_requestbuffers release = {
        .count = 0,
        .type = type,
        .memory = V4L2_MEMORY_MMAP,
    };
    if (ioctl(s_fd, VIDIOC_REQBUFS, &release) != 0) {
        ESP_LOGW(TAG, "REQBUFS(0) 失败: errno=%d", errno);
    }

    if (result != ESP_OK && result != ESP_ERR_INVALID_RESPONSE &&
            result != ESP_ERR_INVALID_STATE) {
        /* 结构性失败（空帧/短帧/超时/映射异常）计入退避；下一次事务仍会
         * 从 STREAMON 开始重新丢弃 ALS_DISCARD_FRAMES 帧预热 AE。 */
        s_diag.errors++;
    }
    return result;
}

esp_err_t als_camera_capture(als_frame_t *out)
{
    return als_camera_capture_ex(out, NULL);
}

esp_err_t als_camera_suspend(bool deep)
{
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    if (deep) {
        /* deinit 失败时保留 s_inited，由下一次 init 先重试释放，避免二次 init。 */
        (void)camera_deinit_video();
        camera_power_off();
    }
    s_diag.ready = false;
    return ESP_OK;
}

bool als_camera_is_ready(void)
{
    return s_inited && s_fd >= 0 && s_diag.ready;
}

void als_camera_get_diag(als_camera_diag_t *diag)
{
    if (diag) {
        *diag = s_diag;
    }
}
