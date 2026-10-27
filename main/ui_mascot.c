#include "ui_mascot.h"

#include <stdint.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "jpeg_decoder.h"
#include "ui_theme.h"

/* target_add_binary_data 生成的符号（按 basename） */
extern const uint8_t mascot_120_jpg_start[] asm("_binary_mascot_120_jpg_start");
extern const uint8_t mascot_120_jpg_end[] asm("_binary_mascot_120_jpg_end");

#define IMG_SIZE       120
#define ROOT_SIZE      132          /* 120 头像 + 6px 动画余量 */
#define IMG_X          6
#define IMG_Y          6
#define RING_SIZE      130
#define RING_X         1
#define RING_Y         1
#define GLOW_IN_SIZE   130

#define SHIFT_AMP      3       /* 待机“歪头”用左右轻移代替旋转 */
#define FLOAT_AMP      4
#define FLOAT_HALF_MS  1000
#define BOUNCE_AMP     6
#define BOUNCE_MS      260
#define SWAY_AMP       4
#define SWAY_MS        320
#define SHAKE_AMP      3
#define SHAKE_MS       90

#define COL_IDLE       lv_color_hex(0x7FB5FF)
#define COL_THINK      lv_color_hex(0xFFC857)

typedef enum {
    M_IDLE = 0,
    M_LISTEN,
    M_THINK,
    M_SPEAK,
    M_MUSIC,
    M_ALERT,
} mascot_state_t;

static const char *TAG = "ui_mascot";

static lv_img_dsc_t s_img_dsc;
static bool s_img_ready;

static lv_obj_t *s_root;
static lv_obj_t *s_glow_out;
static lv_obj_t *s_glow_in;
static lv_obj_t *s_ring;
static lv_obj_t *s_visual;
static lv_obj_t *s_dots[3];
static lv_obj_t *s_note;
static lv_timer_t *s_tilt_timer;
static lv_timer_t *s_pulse_timer;

static ui_state_t s_state = UI_STATE_IDLE;
static bool s_music;
static int s_rms;
static uint32_t s_phase;

/*---------------- JPEG 资源：启动解码一次 ----------------*/
esp_err_t ui_mascot_asset_init(void)
{
    if (s_img_ready) return ESP_OK;

    size_t jpg_len = (size_t)(mascot_120_jpg_end - mascot_120_jpg_start);
    esp_jpeg_image_cfg_t cfg = {
        .indata = (uint8_t *)mascot_120_jpg_start,
        .indata_size = (uint32_t)jpg_len,
        .out_format = JPEG_IMAGE_FORMAT_RGB565,
        .out_scale = JPEG_IMAGE_SCALE_0,
        /* LV_COLOR_16_SWAP=y：LVGL 期望高字节在前，与封面解码保持一致 */
        .flags.swap_color_bytes = 1,
    };

    esp_jpeg_image_output_t info = {0};
    esp_err_t err = esp_jpeg_get_image_info(&cfg, &info);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mascot jpg info failed: %s (%u B)", esp_err_to_name(err),
                 (unsigned)jpg_len);
        return err;
    }

    uint8_t *rgb = heap_caps_malloc(info.output_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rgb == NULL) {
        ESP_LOGE(TAG, "mascot RGB565 PSRAM alloc failed: %u B", (unsigned)info.output_len);
        return ESP_ERR_NO_MEM;
    }

    cfg.outbuf = rgb;
    cfg.outbuf_size = (uint32_t)info.output_len;
    err = esp_jpeg_decode(&cfg, &info);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mascot jpg decode failed: %s", esp_err_to_name(err));
        heap_caps_free(rgb);
        return err;
    }

    if (info.width != IMG_SIZE || info.height != IMG_SIZE ||
        info.output_len < (size_t)IMG_SIZE * IMG_SIZE * 2) {
        ESP_LOGE(TAG, "mascot size %ux%u / %u B invalid", (unsigned)info.width,
                 (unsigned)info.height, (unsigned)info.output_len);
        heap_caps_free(rgb);
        return ESP_ERR_INVALID_SIZE;
    }

    /* 启动时一次性生成圆形 alpha 遮罩：LVGL 8.3 的 lv_img 自身没有 radius，
     * 运行期 clip_corner / transform 既慢又容易在 SPI 分块刷新时闪。
     * 这里把 RGB565 转成 TRUE_COLOR_ALPHA（2B 颜色 + 1B alpha，PSRAM），
     * 圆外 alpha=0，圆边 1px 线性抗锯齿；之后只做 x/y 位置动画。 */
    const int cx = IMG_SIZE / 2, cy = IMG_SIZE / 2;
    const int r = IMG_SIZE / 2, r_in = r - 1;
    const int r2_in = r_in * r_in, r2_out = r * r;
    const size_t argb_len = (size_t)IMG_SIZE * IMG_SIZE * 3;
    uint8_t *argb = heap_caps_malloc(argb_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (argb == NULL) {
        ESP_LOGE(TAG, "mascot RGBA PSRAM alloc failed: %u B", (unsigned)argb_len);
        heap_caps_free(rgb);
        return ESP_ERR_NO_MEM;
    }
    for (int y = 0; y < IMG_SIZE; y++) {
        for (int x = 0; x < IMG_SIZE; x++) {
            size_t si = ((size_t)y * IMG_SIZE + x) * 2;
            size_t di = ((size_t)y * IMG_SIZE + x) * 3;
            argb[di] = rgb[si];
            argb[di + 1] = rgb[si + 1];
            int dx = x - cx, dy = y - cy;
            int d2 = dx * dx + dy * dy;
            int a;
            if (d2 <= r2_in) a = 255;
            else if (d2 >= r2_out) a = 0;
            else a = 255 - (d2 - r2_in) * 255 / (r2_out - r2_in);
            argb[di + 2] = (uint8_t)a;
        }
    }
    heap_caps_free(rgb);

    s_img_dsc.header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA;
    s_img_dsc.header.w = IMG_SIZE;
    s_img_dsc.header.h = IMG_SIZE;
    s_img_dsc.data_size = (uint32_t)argb_len;
    s_img_dsc.data = argb;
    s_img_ready = true;

    ESP_LOGI(TAG, "mascot_120.jpg decoded: %ux%u, %u B RGB565 -> %u B RGBA (PSRAM), "
             "circle alpha mask, PSRAM free=%u",
             (unsigned)info.width, (unsigned)info.height,
             (unsigned)info.output_len, (unsigned)argb_len,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return ESP_OK;
}

/*---------------- 状态辅助 ----------------*/
static mascot_state_t effective_state(void)
{
    switch (s_state) {
    case UI_STATE_LISTENING: return M_LISTEN;
    case UI_STATE_THINKING:  return M_THINK;
    case UI_STATE_SPEAKING:  return M_SPEAK;
    case UI_STATE_ALERT:     return M_ALERT;
    case UI_STATE_IDLE:
    default:
        return s_music ? M_MUSIC : M_IDLE;
    }
}

static lv_color_t state_color(void)
{
    switch (effective_state()) {
    case M_LISTEN: return UI_COLOR_LISTEN;
    case M_THINK:  return COL_THINK;
    case M_SPEAK:  return UI_COLOR_TEXT;
    case M_MUSIC:  return UI_COLOR_MUSIC;
    case M_ALERT:  return UI_COLOR_ALERT;
    case M_IDLE:
    default:       return COL_IDLE;
    }
}

static void color_apply(lv_color_t color)
{
    lv_obj_set_style_bg_color(s_glow_out, color, 0);
    lv_obj_set_style_bg_color(s_glow_in, color, 0);
    lv_obj_set_style_border_color(s_ring, color, 0);
}

static void glow_base(void)
{
    lv_obj_set_style_bg_opa(s_glow_out, LV_OPA_10, 0);
    lv_obj_set_style_bg_opa(s_glow_in, LV_OPA_20, 0);
    lv_obj_set_style_border_opa(s_ring, LV_OPA_70, 0);
}

/*---------------- 动画回调（只改位置，不做缩放/旋转重采样） ----------------*/
static void anim_x_cb(void *obj, int32_t v)
{
    lv_obj_set_x((lv_obj_t *)obj, (lv_coord_t)v);
}

static void anim_y_cb(void *obj, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)obj, (lv_coord_t)v);
}

static void start_loop(lv_obj_t *obj, lv_anim_exec_xcb_t cb,
                       int32_t from, int32_t to, uint32_t half_ms)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, cb);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_time(&a, half_ms);
    lv_anim_set_playback_time(&a, half_ms);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);
}

/*---------------- 各状态动效 ----------------*/
static void state_apply(void)
{
    mascot_state_t st = effective_state();

    lv_anim_del(s_visual, NULL);
    lv_obj_set_pos(s_visual, IMG_X, IMG_Y);   /* 位置动画，不做 zoom/rotate */

    for (int i = 0; i < 3; i++) lv_obj_add_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_note, LV_OBJ_FLAG_HIDDEN);
    glow_base();
    color_apply(state_color());

    switch (st) {
    case M_LISTEN:
        /* 前倾用向下 2px + 光晕跟随 RMS 表达，不缩放图片 */
        lv_obj_set_pos(s_visual, IMG_X, IMG_Y + 2);
        break;

    case M_THINK:
        /* “歪头”用左右轻移 + 头顶三点表达，不旋转图片 */
        start_loop(s_visual, anim_x_cb, IMG_X - 2, IMG_X + 2, 1400);
        for (int i = 0; i < 3; i++) lv_obj_clear_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN);
        break;

    case M_SPEAK:
        /* 快速弹跳（只改 y） */
        start_loop(s_visual, anim_y_cb, IMG_Y, IMG_Y - BOUNCE_AMP, BOUNCE_MS);
        break;

    case M_MUSIC:
        /* 左右摇摆 + 音符 */
        start_loop(s_visual, anim_x_cb, IMG_X - SWAY_AMP, IMG_X + SWAY_AMP, SWAY_MS);
        lv_obj_clear_flag(s_note, LV_OBJ_FLAG_HIDDEN);
        break;

    case M_ALERT:
        /* 快速左右抖动，红色光晕由 pulse_timer 脉动 */
        start_loop(s_visual, anim_x_cb, IMG_X - SHAKE_AMP, IMG_X + SHAKE_AMP, SHAKE_MS);
        break;

    case M_IDLE:
    default:
        /* 上下轻浮 ±4px / 2s；偶尔左右轻移由 idle_shift_timer 触发 */
        start_loop(s_visual, anim_y_cb, IMG_Y - FLOAT_AMP, IMG_Y + FLOAT_AMP, FLOAT_HALF_MS);
        break;
    }
}

/*---------------- 定时器 ----------------*/
static void idle_shift_timer_cb(lv_timer_t *timer)
{
    if (effective_state() != M_IDLE) return;

    int dir = (esp_random() & 1) ? 1 : -1;
    int32_t target = IMG_X + dir * SHIFT_AMP;

    lv_anim_del(s_visual, anim_x_cb);
    int32_t from = lv_obj_get_x(s_visual);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_visual);
    lv_anim_set_exec_cb(&a, anim_x_cb);
    lv_anim_set_values(&a, from, target);
    lv_anim_set_time(&a, 300);
    lv_anim_set_playback_time(&a, 1200);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);

    lv_timer_set_period(timer, 2500 + (esp_random() % 2500));
}

/* 50ms 状态心跳：聆听光晕跟随 RMS、告警红光脉动、思考三点轮转 */
static void pulse_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    s_phase++;
    mascot_state_t st = effective_state();

    if (st == M_LISTEN) {
        lv_obj_set_style_bg_opa(s_glow_out, (lv_opa_t)(10 + s_rms * 30 / 100), 0);
        lv_obj_set_style_bg_opa(s_glow_in, (lv_opa_t)(20 + s_rms * 20 / 100), 0);
        lv_obj_set_style_border_opa(s_ring, (lv_opa_t)(70 + s_rms * 25 / 100), 0);
    } else if (st == M_ALERT) {
        lv_obj_set_style_bg_opa(s_glow_out, (lv_opa_t)(22 + (s_phase % 12) * 2), 0);
        lv_obj_set_style_bg_opa(s_glow_in, (lv_opa_t)(30 + (s_phase % 8) * 2), 0);
        lv_obj_set_style_border_opa(s_ring, (lv_opa_t)(80 + (s_phase % 10) * 2), 0);
    } else if (st == M_THINK) {
        for (int i = 0; i < 3; i++) {
            bool on = (s_phase % 3) == (uint32_t)i;
            lv_obj_set_style_bg_opa(s_dots[i], on ? LV_OPA_COVER : LV_OPA_30, 0);
        }
    }
}

static void mascot_ready_log_cb(lv_timer_t *timer)
{
    ESP_LOGI(TAG, "mascot ready: %s, %ux%u, %u B, internal=%u PSRAM=%u",
             s_img_ready ? "decoded+attached" : "placeholder",
             (unsigned)s_img_dsc.header.w, (unsigned)s_img_dsc.header.h,
             (unsigned)s_img_dsc.data_size,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    (void)timer;
}

/*---------------- 构建 ----------------*/
static void mascot_click_cb(lv_event_t *e)
{
    (void)e;
    intent_post(INTENT_PTT, 0);   /* 点看板娘 = 主页唯一直接操作：进入语音聆听 */
}
static lv_obj_t *make_circle(lv_obj_t *parent, lv_coord_t size,
                             lv_coord_t x, lv_coord_t y,
                             lv_color_t color, lv_opa_t opa)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, size, size);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_style_radius(obj, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(obj, color, 0);
    lv_obj_set_style_bg_opa(obj, opa, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

lv_obj_t *ui_mascot_create(lv_obj_t *parent)
{
    s_root = lv_obj_create(parent);
    lv_obj_remove_style_all(s_root);
    lv_obj_set_size(s_root, ROOT_SIZE, ROOT_SIZE);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* 背后两层光晕 + 状态色圆环 */
    s_glow_out = make_circle(s_root, ROOT_SIZE, 0, 0, COL_IDLE, LV_OPA_10);
    s_glow_in = make_circle(s_root, GLOW_IN_SIZE, (ROOT_SIZE - GLOW_IN_SIZE) / 2,
                            (ROOT_SIZE - GLOW_IN_SIZE) / 2, COL_IDLE, LV_OPA_20);

    /* 112px 头像容器：透明，只负责位置；圆形由启动时生成的 alpha 遮罩完成，
     * 不再使用 clip_corner / transform zoom/rotate。 */
    s_visual = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_visual);
    lv_obj_set_size(s_visual, IMG_SIZE, IMG_SIZE);
    lv_obj_set_pos(s_visual, IMG_X, IMG_Y);
    lv_obj_set_style_bg_opa(s_visual, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(s_visual, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_visual, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_visual, mascot_click_cb, LV_EVENT_CLICKED, NULL);

    if (s_img_ready) {
        lv_obj_t *img = lv_img_create(s_visual);
        lv_img_set_src(img, &s_img_dsc);
        lv_obj_set_pos(img, 0, 0);
        lv_obj_clear_flag(img, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        ESP_LOGI(TAG, "mascot image attached: %ux%u (%u B RGBA, alpha circle)",
                 (unsigned)s_img_dsc.header.w, (unsigned)s_img_dsc.header.h,
                 (unsigned)s_img_dsc.data_size);
    } else {
        lv_obj_t *ph = make_circle(s_visual, IMG_SIZE, 0, 0, UI_COLOR_CARD, LV_OPA_COVER);
        lv_obj_t *placeholder = lv_label_create(ph);
        lv_label_set_text(placeholder, LV_SYMBOL_IMAGE);
        lv_obj_set_style_text_font(placeholder, UI_FONT_NUM_L, 0);
        lv_obj_set_style_text_color(placeholder, UI_COLOR_TEXT, 0);
        lv_obj_center(placeholder);
    }

    s_ring = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_ring);
    lv_obj_set_size(s_ring, RING_SIZE, RING_SIZE);
    lv_obj_set_pos(s_ring, RING_X, RING_Y);
    lv_obj_set_style_radius(s_ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ring, 2, 0);
    lv_obj_set_style_border_color(s_ring, COL_IDLE, 0);
    lv_obj_set_style_border_opa(s_ring, LV_OPA_70, 0);
    lv_obj_clear_flag(s_ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    /* 思考三点：头像上方 */
    for (int i = 0; i < 3; i++) {
        s_dots[i] = make_circle(s_root, 5, 55 + i * 6, 1, COL_THINK, LV_OPA_30);
        lv_obj_add_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN);
    }

    /* 音乐音符：右上角 */
    s_note = lv_label_create(s_root);
    lv_label_set_text(s_note, LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_font(s_note, UI_FONT_NUM_XS, 0);
    lv_obj_set_style_text_color(s_note, UI_COLOR_MUSIC, 0);
    lv_obj_set_pos(s_note, 102, 2);
    lv_obj_add_flag(s_note, LV_OBJ_FLAG_HIDDEN);

    s_tilt_timer = lv_timer_create(idle_shift_timer_cb, 3000, NULL);
    s_pulse_timer = lv_timer_create(pulse_timer_cb, 50, NULL);
    lv_timer_t *ready_log = lv_timer_create(mascot_ready_log_cb, 3000, NULL);
    lv_timer_set_repeat_count(ready_log, 1);            /* 只打一次启动确认 */

    state_apply();
    return s_root;
}

void ui_mascot_set_state(ui_state_t state)
{
    if (state == s_state) return;
    s_state = state;
    if (s_root) state_apply();
}

void ui_mascot_set_music(bool playing)
{
    if (playing == s_music) return;
    s_music = playing;
    if (s_root && s_state == UI_STATE_IDLE) state_apply();
}

void ui_mascot_set_rms(int rms)
{
    if (rms < 0) rms = 0;
    if (rms > 100) rms = 100;
    s_rms = rms;
}
