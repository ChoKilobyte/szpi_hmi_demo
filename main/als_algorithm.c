#include <string.h>
#include "sdkconfig.h"
#include "als_algorithm.h"

#define ALS_WINDOW CONFIG_HMI_AUTO_ALS_FILTER_WINDOW
_Static_assert(ALS_WINDOW >= 1 && ALS_WINDOW <= ALS_ALGO_MAX_WINDOW, "ALS filter window out of range");

/* 初始映射表（架构文档 §6.2）：归一化环境光代理量 → 目标背光 %。
 * 这不是已标定的通用传感器特性；发布前必须按真机五档标定替换。 */
static const struct {
    float l;
    int brightness;
} s_map[] = {
    {0.00f, 10},
    {0.10f, 18},
    {0.22f, 32},
    {0.38f, 50},
    {0.58f, 70},
    {0.78f, 88},
    {1.00f, 100},
};

static int clamp_brightness(int v)
{
    if (v < 10) {
        return 10;
    }
    if (v > 100) {
        return 100;
    }
    return v;
}

static int map_brightness(float l)
{
    const int n = (int)(sizeof(s_map) / sizeof(s_map[0]));
    if (l <= s_map[0].l) {
        return s_map[0].brightness;
    }
    if (l >= s_map[n - 1].l) {
        return s_map[n - 1].brightness;
    }
    for (int i = 1; i < n; i++) {
        if (l <= s_map[i].l) {
            float span = s_map[i].l - s_map[i - 1].l;
            float t = (span > 0.0f) ? (l - s_map[i - 1].l) / span : 0.0f;
            float b = (float)s_map[i - 1].brightness +
                      t * (float)(s_map[i].brightness - s_map[i - 1].brightness);
            return clamp_brightness((int)(b + 0.5f));
        }
    }
    return s_map[n - 1].brightness;
}

static float window_average(const als_algo_t *ctx)
{
    float sum = 0.0f;
    for (int i = 0; i < ctx->count; i++) {
        sum += ctx->l[i];
    }
    return (ctx->count > 0) ? (sum / (float)ctx->count) : 0.0f;
}

void als_algo_reset(als_algo_t *ctx)
{
    if (ctx) {
        memset(ctx, 0, sizeof(*ctx));
    }
}

bool als_algo_measure(const uint8_t *buf, size_t buf_len,
                      uint32_t src_w, uint32_t src_h, size_t stride,
                      uint32_t factor, als_frame_t *out)
{
    if (!out) {
        return false;
    }

    out->valid = false;
    out->mean_y = 0;
    out->dark_pixels = 0;
    out->sat_pixels = 0;
    out->total_pixels = 0;
    out->frame_bytes = 0;
    out->timestamp_us = 0;

    /* 先做完整的结构性校验，任何一项不满足都不得触碰 buf。 */
    if (!buf || buf_len == 0 || src_w == 0 || src_h == 0 ||
            stride < src_w || factor == 0 ||
            (src_w % factor) != 0 || (src_h % factor) != 0 ||
            src_w > UINT16_MAX || src_h > UINT16_MAX) {
        return false;
    }

    /* 不做乘法，避免 32 位 size_t 溢出：先保证整帧行数，再保证末行像素。 */
    if ((size_t)src_h > buf_len / stride) {
        return false;
    }
    if (buf_len - (size_t)(src_h - 1) * stride < src_w) {
        return false;
    }

    out->width = (uint16_t)(src_w / factor);
    out->height = (uint16_t)(src_h / factor);

    /* 中央 80%×80%，边界按 factor 对齐，确保 2x2 块不会越界。 */
    uint32_t x0 = src_w / 10;
    uint32_t y0 = src_h / 10;
    uint32_t x1 = src_w - x0;
    uint32_t y1 = src_h - y0;
    x1 = x0 + ((x1 - x0) / factor) * factor;
    y1 = y0 + ((y1 - y0) / factor) * factor;
    if (x1 <= x0 || y1 <= y0) {
        return false;
    }

    const uint32_t n = factor * factor;
    uint64_t sum = 0;
    uint32_t dark = 0;
    uint32_t sat = 0;
    uint32_t count = 0;

    for (uint32_t y = y0; y < y1; y += factor) {
        for (uint32_t x = x0; x < x1; x += factor) {
            uint32_t acc = 0;
            for (uint32_t dy = 0; dy < factor; dy++) {
                const uint8_t *row = buf + (size_t)(y + dy) * stride;
                for (uint32_t dx = 0; dx < factor; dx++) {
                    acc += row[x + dx];
                }
            }
            uint32_t v = acc / n;
            sum += v;
            if (v < 8) {
                dark++;
            } else if (v > 247) {
                sat++;
            }
            count++;
        }
    }

    if (count == 0) {
        return false;
    }

    out->mean_y = (uint32_t)(sum / count);
    out->dark_pixels = dark;
    out->sat_pixels = sat;
    out->total_pixels = count;

    /* 结构性校验通过即为有效：全黑/全白/极暗/极亮都是真实环境读数，
     * 分别经 als_algo_push 的端点钳制映射到最低/最高背光。
     * dark/sat 仅保留在 out 中供诊断，不再参与有效帧判定；AE 未收敛
     * 造成的过曝帧由开流阶段的丢 8 帧机制处理。 */
    out->valid = true;
    return true;
}

const char *als_algo_invalid_reason(const als_frame_t *frame)
{
    if (!frame) {
        return "null_frame";
    }
    if (frame->total_pixels == 0) {
        return "no_pixels";
    }
    if (!frame->valid) {
        return "structural";
    }
    return "ok";
}

bool als_algo_push(als_algo_t *ctx, const als_frame_t *frame,
                   int current_brightness, int64_t now_us,
                   als_algo_result_t *out)
{
    if (!ctx || !frame || !out || !frame->valid || frame->total_pixels == 0) {
        return false;
    }

    memset(out, 0, sizeof(*out));

    /* 长时间熄屏/暂停后旧历史作废，重新填窗（文档 §6.4）。 */
    if (ctx->last_sample_us != 0 && (now_us - ctx->last_sample_us) > ALS_ALGO_STALE_US) {
        memset(ctx, 0, sizeof(*ctx));   /* 历史连同迟滞确认一起作废 */
    }

    float l = ((float)frame->mean_y - (float)ALS_Y_BLACK) /
              ((float)ALS_Y_WHITE - (float)ALS_Y_BLACK);
    if (l < 0.0f) {
        l = 0.0f;
    } else if (l > 1.0f) {
        l = 1.0f;
    }
    out->l = l;

    ctx->l[ctx->pos] = l;
    ctx->pos = (ctx->pos + 1) % ALS_WINDOW;
    if (ctx->count < ALS_WINDOW) {
        ctx->count++;
    }
    ctx->last_sample_us = now_us;

    float avg = window_average(ctx);
    out->l_avg = avg;
    int mapped = map_brightness(avg);
    out->mapped = mapped;

    int current = clamp_brightness(current_brightness);

    if (mapped > current + CONFIG_HMI_AUTO_ALS_BRIGHTEN_DEADBAND) {
        /* 增亮：一个窗口即可执行。 */
        ctx->dim_confirm = 0;
        out->target = mapped;
        out->changed = true;
    } else if (mapped < current - CONFIG_HMI_AUTO_ALS_DIM_DEADBAND) {
        /* 减亮：连续两个窗口同向才执行，抑制屏幕自反馈闪烁。 */
        ctx->dim_confirm++;
        if (ctx->dim_confirm >= 2) {
            ctx->dim_confirm = 0;
            out->target = mapped;
            out->changed = true;
        } else {
            out->dim_pending = true;
        }
    } else {
        /* 死区内：保持目标不变。 */
        ctx->dim_confirm = 0;
    }

    return true;
}
