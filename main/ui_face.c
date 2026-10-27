#include "ui_face.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_timer.h"
#include "ui_theme.h"

#define FACE_ANIM_MS       250
#define FACE_RING_MARGIN   8
#define FACE_TIMER_MS      60       /* 状态弧/思考轨道限制到约 17fps */

/* GIF 保留素材原生 40ms/25fps 节奏；用页面、覆盖层和熄屏暂停控制 CPU 开销。 */

/* EMBED_FILES 生成的 Flash 只读符号，GIF 压缩数据不复制到 RAM。 */
extern const uint8_t idle_neutral_gif_start[] asm("_binary_idle_neutral_gif_start");
extern const uint8_t happy_gif_start[] asm("_binary_happy_gif_start");
extern const uint8_t sad_gif_start[] asm("_binary_sad_gif_start");
extern const uint8_t surprised_gif_start[] asm("_binary_surprised_gif_start");
extern const uint8_t thinking_gif_start[] asm("_binary_thinking_gif_start");
extern const uint8_t sleepy_gif_start[] asm("_binary_sleepy_gif_start");
extern const uint8_t confused_gif_start[] asm("_binary_confused_gif_start");
extern const uint8_t screensaver_sleepy_64_gif_start[] asm("_binary_screensaver_sleepy_64_gif_start");
extern const uint8_t alert_80_gif_start[] asm("_binary_alert_80_gif_start");

#define FISH_GIF_DSC(symbol) { \
    .header.always_zero = 0, \
    .header.w = 0, \
    .header.h = 0, \
    .header.cf = LV_IMG_CF_RAW, \
    .data_size = 0, \
    .data = symbol, \
}

static const lv_img_dsc_t s_fish_gifs[] = {
    [UI_FACE_NEUTRAL]   = FISH_GIF_DSC(idle_neutral_gif_start),
    [UI_FACE_HAPPY]     = FISH_GIF_DSC(happy_gif_start),
    [UI_FACE_SAD]       = FISH_GIF_DSC(sad_gif_start),
    [UI_FACE_SURPRISED] = FISH_GIF_DSC(surprised_gif_start),
    [UI_FACE_THINKING]  = FISH_GIF_DSC(thinking_gif_start),
    [UI_FACE_SLEEPY]    = FISH_GIF_DSC(sleepy_gif_start),
    [UI_FACE_CONFUSED]  = FISH_GIF_DSC(confused_gif_start),
};

static const lv_img_dsc_t s_screensaver_gif = FISH_GIF_DSC(screensaver_sleepy_64_gif_start);
static const lv_img_dsc_t s_alert_gif = FISH_GIF_DSC(alert_80_gif_start);

/* 参数全部按鱼身基准直径的百分比描述，同一表驱动 30/64/80/144px 各档尺寸。 */
typedef struct {
    int eye_w, eye_h, eye_y;
    int gaze_x;
    int mouth_w, mouth_h, mouth_y;
    int mouth_kind;          /* 0直线 1微笑 2难过 3张口 */
    int blush_opa;
    int tilt;
} face_params_t;

enum {
    MOUTH_LINE = 0,
    MOUTH_SMILE,
    MOUTH_FROWN,
    MOUTH_OPEN,
};

static const face_params_t s_emotions[] = {
    [UI_FACE_NEUTRAL]   = { 12, 22, 38,  0, 20,  4, 65, MOUTH_LINE,   60,   0 },
    [UI_FACE_HAPPY]     = { 13, 20, 37,  0, 28, 16, 61, MOUTH_SMILE, 150,   0 },
    [UI_FACE_SAD]       = { 12, 15, 40,  0, 23, 12, 66, MOUTH_FROWN,  45,   0 },
    [UI_FACE_SURPRISED] = { 14, 28, 35,  0, 17, 20, 62, MOUTH_OPEN,   80,   0 },
    [UI_FACE_THINKING]  = { 13, 11, 39, -5, 18,  4, 66, MOUTH_LINE,   35,  12 },
    [UI_FACE_SLEEPY]    = { 17,  4, 42,  0, 15,  7, 67, MOUTH_SMILE,  25,   0 },
    [UI_FACE_CONFUSED]  = { 13, 18, 38,  3, 21,  4, 66, MOUTH_LINE,   70, -18 },
};

typedef struct face_ctx {
    lv_obj_t *root;
    lv_obj_t *body;
    lv_obj_t *tail[2];
    lv_obj_t *fin;
    lv_obj_t *eye[2];
    lv_obj_t *eye_glint[2];
    lv_obj_t *blush[2];             /* 鱼鳃短纹，不再是人脸腮红 */
    lv_obj_t *mouth;
    lv_obj_t *lip[2];
    lv_obj_t *gif;                  /* 64/80/144px 大肥鱼；30px 保持矢量 */
    lv_obj_t *ring;
    lv_obj_t *orbit[3];
    lv_timer_t *timer;
    const lv_img_dsc_t *active_src;
    struct face_ctx *next;
    int size;
    face_params_t cur;
    face_params_t from;
    face_params_t to;
    ui_face_emotion_t desired_emotion;  /* 协议期望情绪，离线时不覆盖 */
    ui_face_emotion_t display_emotion;  /* 实际显示情绪，离线强制 SLEEPY */
    ui_state_t voice;
    int mic_rms;
    int output_rms;
    int blink_pct;
    bool online;
    bool gif_active;
    bool ring_style_ready;
    bool orbit_show;
    uint32_t ring_color;
    int ring_size;
    int ring_width;
    int ring_obj_opa;
    int arc_opa;
    int root_translate_x;
    int root_translate_y;
    int body_palette;
    int64_t next_blink_ms;
} face_ctx_t;

static lv_obj_t *s_status_face = NULL;
static face_ctx_t *s_faces = NULL;
static bool s_display_off = false;

static bool face_gif_visible(const face_ctx_t *ctx);
static void face_gif_sync(face_ctx_t *ctx);

static int pct(int size, int value)
{
    return (size * value + 50) / 100;
}

static const lv_img_dsc_t *face_gif_source(const face_ctx_t *ctx)
{
    if (ctx->size == 64) return &s_screensaver_gif;
    if (ctx->size == 80) return &s_alert_gif;
    return &s_fish_gifs[ctx->display_emotion];
}

static void face_gif_apply(face_ctx_t *ctx)
{
    const lv_img_dsc_t *src = face_gif_source(ctx);
    lv_gif_t *gif = (lv_gif_t *)ctx->gif;
    if (ctx->active_src == src && gif->gif) {
        face_gif_sync(ctx);
        return;
    }

    /* 先打开并解出新首帧，再替换旧解码器；任何失败都保留旧图。 */
    gd_GIF *new_gif = gd_open_gif_data(src->data);
    if (new_gif == NULL) {
        face_gif_sync(ctx);
        return;
    }
    if (gd_get_frame(new_gif) != 1) {
        gd_close_gif(new_gif);
        face_gif_sync(ctx);
        return;
    }
    gd_render_frame(new_gif, new_gif->canvas);

    if (gif->gif) {
        lv_img_cache_invalidate_src(&gif->imgdsc);
        gd_close_gif(gif->gif);
    }
    gif->gif = new_gif;
    gif->imgdsc.data = new_gif->canvas;
    gif->imgdsc.header.always_zero = 0;
    gif->imgdsc.header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA;
    gif->imgdsc.header.h = new_gif->height;
    gif->imgdsc.header.w = new_gif->width;
    gif->last_call = lv_tick_get();
    ctx->active_src = src;

    /* 直接发布已解码首帧，不经过 lv_gif_set_src 中会被节流的空回调。 */
    lv_img_set_src(ctx->gif, &gif->imgdsc);
    lv_img_cache_invalidate_src(lv_img_get_src(ctx->gif));
    lv_obj_invalidate(ctx->gif);
    face_gif_sync(ctx);
}

static void face_gif_sync(face_ctx_t *ctx)
{
    lv_gif_t *gif = (lv_gif_t *)ctx->gif;
    bool active = gif->gif && face_gif_visible(ctx);
    if (active == ctx->gif_active) return;
    if (active) lv_timer_resume(gif->timer);
    else lv_timer_pause(gif->timer);
    ctx->gif_active = active;
}

static void face_render(face_ctx_t *ctx)
{
    int blink_h = ctx->display_emotion == UI_FACE_SLEEPY ? 1 : ctx->cur.eye_h;
    if (ctx->blink_pct > 0 && ctx->display_emotion != UI_FACE_SLEEPY) {
        blink_h = blink_h * (100 - ctx->blink_pct) / 100;
        if (blink_h < 2) blink_h = 2;
    }

    for (int i = 0; i < 2; i++) {
        int w = pct(ctx->size, ctx->cur.eye_w);
        int h = pct(ctx->size, blink_h);
        if (w < 2) w = 2;
        if (h < 2) h = 2;
        int center_x = ctx->size * (i == 0 ? 42 : 65) / 100 + pct(ctx->size, ctx->cur.gaze_x);
        int x = FACE_RING_MARGIN + center_x - w / 2;
        int y = FACE_RING_MARGIN + pct(ctx->size, ctx->cur.eye_y) - h / 2;
        lv_obj_set_size(ctx->eye[i], w, h);
        lv_obj_set_pos(ctx->eye[i], x, y);
        lv_obj_set_style_radius(ctx->eye[i], LV_RADIUS_CIRCLE, 0);

        /* 高光固定在鱼眼左上，闭眼时随眼球一起隐藏。 */
        int glint = ctx->size >= 100 ? 5 : 1;
        lv_obj_set_size(ctx->eye_glint[i], glint, glint);
        lv_obj_set_pos(ctx->eye_glint[i], x + w / 4, y + h / 5);
        if (h <= 2 || ctx->display_emotion == UI_FACE_SLEEPY) {
            lv_obj_add_flag(ctx->eye_glint[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(ctx->eye_glint[i], LV_OBJ_FLAG_HIDDEN);
        }

        int bw = pct(ctx->size, 13);
        int bh = ctx->size >= 100 ? 3 : 1;
        int bx = FACE_RING_MARGIN + ctx->size * (i == 0 ? 32 : 62) / 100;
        int by = FACE_RING_MARGIN + pct(ctx->size, 58);
        lv_obj_set_size(ctx->blush[i], bw, bh);
        lv_obj_set_pos(ctx->blush[i], bx, by);
        lv_obj_set_style_bg_opa(ctx->blush[i], (lv_opa_t)ctx->cur.blush_opa, 0);
    }

    int mouth_kind = ctx->cur.mouth_kind;
    int mouth_w = ctx->cur.mouth_w;
    int mouth_h = ctx->cur.mouth_h;
    if (ctx->voice == UI_STATE_SPEAKING) {
        int talk = ctx->output_rms;
        if ((esp_timer_get_time() / 1000) % 320 >= 160) talk = talk * 45 / 100;
        mouth_kind = MOUTH_OPEN;
        mouth_w = 18 + talk / 12;
        mouth_h = 8 + talk / 5;
    }
    int mw = pct(ctx->size, mouth_w) * 3 / 4;
    int mh = pct(ctx->size, mouth_h);
    if (mw < 4) mw = 4;
    if (mh < (mouth_kind == MOUTH_OPEN ? 3 : 2)) mh = mouth_kind == MOUTH_OPEN ? 3 : 2;
    if (mouth_kind != MOUTH_OPEN && mh > 5) mh = 5;
    int mx = FACE_RING_MARGIN + ctx->size * 82 / 100 - mw / 2;
    int my = FACE_RING_MARGIN + pct(ctx->size, ctx->cur.mouth_y);
    lv_obj_set_size(ctx->mouth, mw, mh);
    lv_obj_set_pos(ctx->mouth, mx, my);

    /* 上下唇之间保留 1~2px 深色开口，避免说话时张嘴被完全盖住。 */
    int lip_h = (mh - 1) / 2;
    if (lip_h < 1) lip_h = 1;
    if (mouth_kind != MOUTH_OPEN) lip_h = ctx->size >= 100 ? 4 : 2;
    for (int i = 0; i < 2; i++) {
        int ly = my + (i == 0 ? 0 : mh - lip_h);
        lv_obj_set_size(ctx->lip[i], mw, lip_h);
        lv_obj_set_pos(ctx->lip[i], mx, ly);
        int angle = ctx->cur.tilt * 10;
        if (mouth_kind == MOUTH_SMILE) angle += i == 0 ? -80 : 80;
        if (mouth_kind == MOUTH_FROWN) angle += i == 0 ? 80 : -80;
        lv_obj_set_style_transform_angle(ctx->lip[i], angle, 0);
    }

    int fin_angle = ctx->cur.tilt * 8;
    if (ctx->display_emotion == UI_FACE_HAPPY) fin_angle -= 180;
    if (ctx->display_emotion == UI_FACE_SAD) fin_angle += 220;
    if (ctx->display_emotion == UI_FACE_SURPRISED) fin_angle -= 260;
    lv_obj_set_style_transform_angle(ctx->fin, fin_angle, 0);
}

static void emotion_exec(void *var, int32_t value)
{
    face_ctx_t *ctx = (face_ctx_t *)var;
#define LERP_FIELD(field) ctx->cur.field = ctx->from.field + (ctx->to.field - ctx->from.field) * value / FACE_ANIM_MS
    LERP_FIELD(eye_w);
    LERP_FIELD(eye_h);
    LERP_FIELD(eye_y);
    LERP_FIELD(gaze_x);
    LERP_FIELD(mouth_w);
    LERP_FIELD(mouth_h);
    LERP_FIELD(mouth_y);
    LERP_FIELD(blush_opa);
    LERP_FIELD(tilt);
#undef LERP_FIELD
    if (value >= FACE_ANIM_MS / 2) ctx->cur.mouth_kind = ctx->to.mouth_kind;
    face_render(ctx);
}

static ui_face_emotion_t emotion_from_string(const char *emotion)
{
    if (emotion == NULL) return UI_FACE_NEUTRAL;
    if (!strcmp(emotion, "happy") || !strcmp(emotion, "laughing") ||
        !strcmp(emotion, "funny") || !strcmp(emotion, "loving") ||
        !strcmp(emotion, "relaxed") || !strcmp(emotion, "delicious") ||
        !strcmp(emotion, "kissy") || !strcmp(emotion, "confident") ||
        !strcmp(emotion, "winking")) return UI_FACE_HAPPY;
    if (!strcmp(emotion, "sad") || !strcmp(emotion, "crying") ||
        !strcmp(emotion, "angry") || !strcmp(emotion, "embarrassed")) return UI_FACE_SAD;
    if (!strcmp(emotion, "surprised") || !strcmp(emotion, "shock")) return UI_FACE_SURPRISED;
    if (!strcmp(emotion, "thinking")) return UI_FACE_THINKING;
    if (!strcmp(emotion, "sleepy")) return UI_FACE_SLEEPY;
    if (!strcmp(emotion, "confused") || !strcmp(emotion, "silly")) return UI_FACE_CONFUSED;
    /* neutral、cool 及协议外值都安全回退，不让未知字符串毁掉表情状态。 */
    return UI_FACE_NEUTRAL;
}

void ui_face_set_emotion(lv_obj_t *face, const char *emotion)
{
    if (face == NULL) return;
    face_ctx_t *ctx = (face_ctx_t *)lv_obj_get_user_data(face);
    if (ctx == NULL) return;
    ctx->desired_emotion = emotion_from_string(emotion);
    ctx->display_emotion = ctx->online ? ctx->desired_emotion : UI_FACE_SLEEPY;
    ctx->from = ctx->cur;
    ctx->to = s_emotions[ctx->display_emotion];
    if (ctx->gif) {
        face_gif_apply(ctx);
        return;
    }
    lv_anim_del(ctx, emotion_exec);       /* 新情绪覆盖旧情绪，从当前属性接续 */
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, ctx);
    lv_anim_set_values(&a, 0, FACE_ANIM_MS);
    lv_anim_set_time(&a, FACE_ANIM_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, emotion_exec);
    lv_anim_start(&a);
}

static bool face_visible(const face_ctx_t *ctx)
{
    const lv_obj_t *obj = ctx->root;
    while (obj) {
        if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) return false;
        obj = lv_obj_get_parent(obj);
    }

    /* 三页只是上下移动，并没有 hidden 标志；屏幕外的大脸也不必刷新。 */
    lv_area_t coords;
    lv_obj_get_coords(ctx->root, &coords);
    return coords.x2 >= 0 && coords.y2 >= 0 && coords.x1 < 320 && coords.y1 < 240;
}

static bool face_gif_visible(const face_ctx_t *ctx)
{
    if (s_display_off) return false;
    if (!face_visible(ctx)) return false;

    /* 屏保/告警只是盖在主页上，并不会给主页加 hidden。只让最上层
     * 全屏层里的 GIF 解码，避免被遮住的主页仍在后台逐帧刷新。 */
    lv_obj_t *top = lv_layer_top();
    for (int i = (int)lv_obj_get_child_cnt(top) - 1; i >= 0; i--) {
        lv_obj_t *overlay = lv_obj_get_child(top, i);
        if (lv_obj_has_flag(overlay, LV_OBJ_FLAG_HIDDEN)) continue;
        lv_area_t coords;
        lv_obj_get_coords(overlay, &coords);
        if (coords.x1 > 0 || coords.y1 > 0 || coords.x2 < 319 || coords.y2 < 239) continue;

        const lv_obj_t *obj = ctx->root;
        while (obj) {
            if (obj == overlay) return true;
            obj = lv_obj_get_parent(obj);
        }
        return false;
    }
    return true;
}

static void blink_exec(void *var, int32_t value)
{
    face_ctx_t *ctx = (face_ctx_t *)var;
    ctx->blink_pct = value <= 50 ? value * 2 : (100 - value) * 2;
    face_render(ctx);
}

static void blink_ready(lv_anim_t *a)
{
    face_ctx_t *ctx = (face_ctx_t *)a->var;
    ctx->blink_pct = 0;
    face_render(ctx);
}

static lv_color_t voice_color(ui_state_t state)
{
    switch (state) {
    case UI_STATE_LISTENING: return UI_COLOR_LISTEN;
    case UI_STATE_THINKING:  return UI_COLOR_THINK;
    case UI_STATE_SPEAKING:  return lv_color_hex(0x7EC8FF);
    case UI_STATE_ALERT:     return UI_COLOR_ALERT;
    default:                 return UI_COLOR_TRACK;
    }
}

static void face_tick(lv_timer_t *timer)
{
    face_ctx_t *ctx = (face_ctx_t *)timer->user_data;
    bool visible = ctx->gif ? face_gif_visible(ctx) : face_visible(ctx);
    if (ctx->gif) {
        /* lv_gif 原生定时器不看 hidden；后台页只保留首帧，不做无效解码。 */
        face_gif_sync(ctx);
    }
    if (!visible) return;
    int64_t now_ms = esp_timer_get_time() / 1000;

    /* 随机眨眼平均约 4.5s；每次完成后重新抽取 3.5–5.5s。 */
    if (!ctx->gif && now_ms >= ctx->next_blink_ms &&
        ctx->voice != UI_STATE_ALERT && ctx->online) {
        ctx->next_blink_ms = now_ms + 3500 + rand() % 2001;
        lv_anim_del(ctx, blink_exec);
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, ctx);
        lv_anim_set_values(&a, 0, 100);
        lv_anim_set_time(&a, 180);
        lv_anim_set_exec_cb(&a, blink_exec);
        lv_anim_set_ready_cb(&a, blink_ready);
        lv_anim_start(&a);
    }

    bool ring_on = ctx->online;
    int ring_obj_opa = ring_on ? LV_OPA_COVER : LV_OPA_TRANSP;
    uint32_t ring_color = lv_color_to32(voice_color(ctx->voice));
    lv_coord_t width = 4;
    lv_opa_t opa = 170;
    int ring_size = ctx->size + FACE_RING_MARGIN * 2;

    if (!ctx->online) {
        opa = LV_OPA_TRANSP;
    } else if (ctx->voice == UI_STATE_LISTENING) {
        width = 4 + ctx->mic_rms / 34;
        ring_size += ctx->mic_rms * 8 / 100;
        opa = 130 + ctx->mic_rms;
    } else if (ctx->voice == UI_STATE_SPEAKING) {
        width = 4 + ctx->output_rms / 40;
        opa = 90 + ctx->output_rms * 3 / 2;
    } else if (ctx->voice == UI_STATE_IDLE) {
        opa = 120;       /* 稳态不制造整圆重绘，主脸的 GIF 已提供待机动感 */
    } else if (ctx->voice == UI_STATE_ALERT) {
        opa = 150 + (lv_trigo_sin((now_ms * 360 / 700) % 360) + 32768) * 100 / 65536;
    }
    if (opa > 240) opa = 240;
    if (!ctx->ring_style_ready || ctx->ring_obj_opa != ring_obj_opa) {
        lv_obj_set_style_opa(ctx->ring, ring_obj_opa, 0);
        ctx->ring_obj_opa = ring_obj_opa;
    }
    if (!ctx->ring_style_ready || ctx->ring_color != ring_color) {
        lv_color_t color = voice_color(ctx->voice);
        lv_obj_set_style_arc_color(ctx->ring, color, LV_PART_MAIN);
        lv_obj_set_style_arc_color(ctx->ring, color, LV_PART_INDICATOR);
        ctx->ring_color = ring_color;
    }
    if (!ctx->ring_style_ready || ctx->ring_size != ring_size) {
        lv_obj_set_size(ctx->ring, ring_size, ring_size);
        lv_obj_center(ctx->ring);
        ctx->ring_size = ring_size;
    }
    if (!ctx->ring_style_ready || ctx->ring_width != width) {
        lv_obj_set_style_arc_width(ctx->ring, width, LV_PART_MAIN);
        lv_obj_set_style_arc_width(ctx->ring, width, LV_PART_INDICATOR);
        ctx->ring_width = width;
    }
    if (!ctx->ring_style_ready || ctx->arc_opa != opa) {
        lv_obj_set_style_arc_opa(ctx->ring, opa, LV_PART_MAIN);
        lv_obj_set_style_arc_opa(ctx->ring, opa, LV_PART_INDICATOR);
        ctx->arc_opa = opa;
    }
    ctx->ring_style_ready = true;

    bool show_orbit = ctx->online && ctx->voice == UI_STATE_THINKING;
    for (int i = 0; i < 3; i++) {
        if (show_orbit) {
            int angle = (now_ms * 360 / 1600 + i * 120) % 360;
            int radius = ctx->size / 2 + 5;
            int x = ctx->size / 2 + FACE_RING_MARGIN + radius * lv_trigo_sin(angle + 90) / 32768;
            int y = ctx->size / 2 + FACE_RING_MARGIN + radius * lv_trigo_sin(angle) / 32768;
            lv_obj_set_pos(ctx->orbit[i], x - 3, y - 3);
        }
    }
    if (show_orbit != ctx->orbit_show) {
        for (int i = 0; i < 3; i++) {
            if (show_orbit) lv_obj_clear_flag(ctx->orbit[i], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(ctx->orbit[i], LV_OBJ_FLAG_HIDDEN);
        }
        ctx->orbit_show = show_orbit;
    }

    if (!ctx->gif && ctx->voice == UI_STATE_SPEAKING) face_render(ctx);

    int shake = 0;
    if (ctx->voice == UI_STATE_ALERT) {
        shake = lv_trigo_sin((now_ms * 360 / 180) % 360) * 4 / 32768;
    }
    int translate_y = !ctx->online || ctx->display_emotion == UI_FACE_SLEEPY ?
                      (ctx->size >= 100 ? 8 : 1) : 0;
    if (ctx->root_translate_x != shake) {
        lv_obj_set_style_translate_x(ctx->root, shake, 0);
        ctx->root_translate_x = shake;
    }
    if (ctx->root_translate_y != translate_y) {
        lv_obj_set_style_translate_y(ctx->root, translate_y, 0);
        ctx->root_translate_y = translate_y;
    }
    if (ctx->gif) return;

    bool alert = ctx->voice == UI_STATE_ALERT;
    int body_palette = !ctx->online ? 2 : alert ? 1 : 0;
    if (ctx->body_palette != body_palette) {
        lv_color_t body_color = !ctx->online ? lv_color_hex(0x607784) :
                                alert ? lv_color_hex(0xFF4D5E) :
                                ctx->size <= 30 ? lv_color_hex(0x25C7B7) : lv_color_hex(0x4D6BFE);
        lv_obj_set_style_bg_color(ctx->body, body_color, 0);
        lv_obj_set_style_bg_grad_color(ctx->body,
                                       !ctx->online ? lv_color_hex(0x44545E) :
                                       alert ? lv_color_hex(0xFF9B54) : lv_color_hex(0x25C7B7), 0);
        lv_color_t fin_color = alert ? lv_color_hex(0xFF8A65) : lv_color_hex(0x35BFC6);
        for (int i = 0; i < 2; i++) {
            lv_obj_set_style_bg_color(ctx->tail[i], fin_color, 0);
            lv_obj_set_style_transform_angle(ctx->tail[i],
                                             (i == 0 ? -1 : 1) * (alert ? 520 : 280), 0);
        }
        lv_obj_set_style_bg_color(ctx->fin, fin_color, 0);
        lv_obj_set_style_transform_zoom(ctx->fin, alert ? 340 : 256, 0);
        ctx->body_palette = body_palette;
    }
}

static void face_create_gif(face_ctx_t *ctx)
{
    /* 深色不透明方图由父容器裁成圆形，透明底色避免边缘露出白环。 */
    lv_obj_t *frame = lv_obj_create(ctx->root);
    lv_obj_set_size(frame, ctx->size, ctx->size);
    lv_obj_set_pos(frame, FACE_RING_MARGIN, FACE_RING_MARGIN);
    lv_obj_set_style_radius(frame, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_clip_corner(frame, true, 0);
    lv_obj_set_style_bg_opa(frame, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(frame, 0, 0);
    lv_obj_set_style_pad_all(frame, 0, 0);
    lv_obj_clear_flag(frame, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    ctx->gif = lv_gif_create(frame);
    lv_obj_clear_flag(ctx->gif, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    /* 压缩源留在 Flash；canvas 随解码器一次分配，三档均大于 4KB，
     * 按 SPIRAM_MALLOC_ALWAYSINTERNAL 配置落入 PSRAM；LZW 表仅解码时临时申请。 */
    face_gif_apply(ctx);
}

static void face_deleted(lv_event_t *e)
{
    face_ctx_t *ctx = (face_ctx_t *)lv_event_get_user_data(e);
    face_ctx_t **link = &s_faces;
    while (*link) {
        if (*link == ctx) {
            *link = ctx->next;
            break;
        }
        link = &(*link)->next;
    }
    lv_anim_del(ctx, NULL);
    lv_timer_del(ctx->timer);
    free(ctx);
}

lv_obj_t *ui_face_create(lv_obj_t *parent, int size)
{
    face_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) return NULL;
    ctx->size = size;
    ctx->desired_emotion = UI_FACE_NEUTRAL;
    ctx->display_emotion = UI_FACE_NEUTRAL;
    ctx->voice = UI_STATE_IDLE;
    ctx->online = true;
    ctx->body_palette = -1;
    ctx->next_blink_ms = esp_timer_get_time() / 1000 + 3500 + rand() % 2001;
    ctx->cur = s_emotions[UI_FACE_NEUTRAL];
    ctx->from = ctx->cur;
    ctx->to = ctx->cur;

    ctx->root = lv_obj_create(parent);
    lv_obj_set_user_data(ctx->root, ctx);
    lv_obj_set_size(ctx->root, size + FACE_RING_MARGIN * 2, size + FACE_RING_MARGIN * 2);
    lv_obj_set_style_bg_opa(ctx->root, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ctx->root, 0, 0);
    lv_obj_set_style_pad_all(ctx->root, 0, 0);
    lv_obj_clear_flag(ctx->root, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(ctx->root, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_add_event_cb(ctx->root, face_deleted, LV_EVENT_DELETE, ctx);

    ctx->ring = lv_arc_create(ctx->root);
    lv_obj_set_size(ctx->ring, size + FACE_RING_MARGIN * 2, size + FACE_RING_MARGIN * 2);
    lv_obj_center(ctx->ring);
    lv_arc_set_bg_angles(ctx->ring, 0, 360);
    lv_arc_set_angles(ctx->ring, 0, 360);
    lv_obj_remove_style(ctx->ring, NULL, LV_PART_KNOB);
    lv_obj_set_style_arc_width(ctx->ring, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_width(ctx->ring, 4, LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(ctx->ring, 170, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(ctx->ring, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_clear_flag(ctx->ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    if (size > 30) face_create_gif(ctx);

    if (ctx->gif == NULL) {
        /* 圆胖鱼身略扁，蓝到青绿渐变；尾鳍在底层，侧鳍在上层。 */
        int body_w = size * 94 / 100;
        int body_h = size * (size <= 30 ? 80 : 72) / 100;
        for (int i = 0; i < 2; i++) {
            ctx->tail[i] = lv_obj_create(ctx->root);
            lv_obj_set_size(ctx->tail[i], size * 25 / 100 + 2, size * 23 / 100 + 2);
            lv_obj_set_pos(ctx->tail[i], FACE_RING_MARGIN - size / 20,
                           FACE_RING_MARGIN + size * (i == 0 ? 23 : 49) / 100);
            lv_obj_set_style_radius(ctx->tail[i], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(ctx->tail[i], lv_color_hex(0x35BFC6), 0);
            lv_obj_set_style_bg_opa(ctx->tail[i], LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(ctx->tail[i], 0, 0);
            lv_obj_set_style_pad_all(ctx->tail[i], 0, 0);
            lv_obj_clear_flag(ctx->tail[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        }

        ctx->body = lv_obj_create(ctx->root);
        lv_obj_set_size(ctx->body, body_w, body_h);
        lv_obj_set_pos(ctx->body, FACE_RING_MARGIN + size * 3 / 100,
                       FACE_RING_MARGIN + size * 14 / 100);
        lv_obj_set_style_radius(ctx->body, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(ctx->body, lv_color_hex(0x4D6BFE), 0);
        lv_obj_set_style_bg_grad_color(ctx->body, lv_color_hex(0x25C7B7), 0);
        if (size > 30) lv_obj_set_style_bg_grad_dir(ctx->body, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(ctx->body, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(ctx->body, 0, 0);
        lv_obj_set_style_shadow_width(ctx->body, 0, 0);
        lv_obj_set_style_pad_all(ctx->body, 0, 0);
        lv_obj_clear_flag(ctx->body, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

        ctx->fin = lv_obj_create(ctx->root);
        lv_obj_set_size(ctx->fin, size * 24 / 100 + 2, size * 15 / 100 + 2);
        lv_obj_set_pos(ctx->fin, FACE_RING_MARGIN + size * 43 / 100,
                       FACE_RING_MARGIN + size * 63 / 100);
        lv_obj_set_style_radius(ctx->fin, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(ctx->fin, lv_color_hex(0x35BFC6), 0);
        lv_obj_set_style_bg_opa(ctx->fin, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(ctx->fin, 0, 0);
        lv_obj_set_style_pad_all(ctx->fin, 0, 0);
        lv_obj_clear_flag(ctx->fin, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

        for (int i = 0; i < 2; i++) {
            ctx->eye[i] = lv_obj_create(ctx->root);
            lv_obj_set_style_bg_color(ctx->eye[i], lv_color_hex(0x102A43), 0);
            lv_obj_set_style_bg_opa(ctx->eye[i], LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(ctx->eye[i], 0, 0);
            lv_obj_set_style_pad_all(ctx->eye[i], 0, 0);
            lv_obj_clear_flag(ctx->eye[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

            ctx->eye_glint[i] = lv_obj_create(ctx->root);
            lv_obj_set_style_radius(ctx->eye_glint[i], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(ctx->eye_glint[i], lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_bg_opa(ctx->eye_glint[i], LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(ctx->eye_glint[i], 0, 0);
            lv_obj_set_style_pad_all(ctx->eye_glint[i], 0, 0);
            lv_obj_clear_flag(ctx->eye_glint[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

            ctx->blush[i] = lv_obj_create(ctx->root);
            lv_obj_set_style_radius(ctx->blush[i], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(ctx->blush[i], lv_color_hex(0xB2F5EA), 0);
            lv_obj_set_style_border_width(ctx->blush[i], 0, 0);
            lv_obj_set_style_pad_all(ctx->blush[i], 0, 0);
            lv_obj_clear_flag(ctx->blush[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        }

        ctx->mouth = lv_obj_create(ctx->root);
        lv_obj_set_style_radius(ctx->mouth, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(ctx->mouth, lv_color_hex(0x173B57), 0);
        lv_obj_set_style_bg_opa(ctx->mouth, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(ctx->mouth, 0, 0);
        lv_obj_set_style_pad_all(ctx->mouth, 0, 0);
        lv_obj_clear_flag(ctx->mouth, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

        for (int i = 0; i < 2; i++) {
            ctx->lip[i] = lv_obj_create(ctx->root);
            lv_obj_set_style_radius(ctx->lip[i], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(ctx->lip[i], lv_color_hex(0x8CF2E2), 0);
            lv_obj_set_style_bg_opa(ctx->lip[i], LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(ctx->lip[i], 0, 0);
            lv_obj_set_style_pad_all(ctx->lip[i], 0, 0);
            lv_obj_clear_flag(ctx->lip[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        }

        /* 小尺寸显式固定层级：鱼身必须压住尾鳍，五官必须压住鱼身。 */
        lv_obj_move_background(ctx->ring);
        lv_obj_move_foreground(ctx->body);
        lv_obj_move_foreground(ctx->fin);
        for (int i = 0; i < 2; i++) {
            lv_obj_move_foreground(ctx->eye[i]);
            lv_obj_move_foreground(ctx->eye_glint[i]);
            lv_obj_move_foreground(ctx->blush[i]);
        }
        lv_obj_move_foreground(ctx->mouth);
        for (int i = 0; i < 2; i++) lv_obj_move_foreground(ctx->lip[i]);
    }

    for (int i = 0; i < 3; i++) {
        ctx->orbit[i] = lv_obj_create(ctx->root);
        lv_obj_set_size(ctx->orbit[i], size >= 100 ? 7 : 4, size >= 100 ? 7 : 4);
        lv_obj_set_style_radius(ctx->orbit[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(ctx->orbit[i], UI_COLOR_THINK, 0);
        lv_obj_set_style_border_width(ctx->orbit[i], 0, 0);
        lv_obj_set_style_pad_all(ctx->orbit[i], 0, 0);
        lv_obj_clear_flag(ctx->orbit[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(ctx->orbit[i], LV_OBJ_FLAG_HIDDEN);
    }

    if (ctx->gif == NULL) {
        face_render(ctx);
    }

    ctx->timer = lv_timer_create(face_tick, FACE_TIMER_MS, ctx);
    ctx->next = s_faces;
    s_faces = ctx;
    if (s_display_off) lv_timer_pause(ctx->timer);
    return ctx->root;
}

void ui_face_set_display_off(bool off)
{
    if (s_display_off == off) return;
    s_display_off = off;
    for (face_ctx_t *ctx = s_faces; ctx; ctx = ctx->next) {
        if (off) {
            lv_timer_pause(ctx->timer);
            if (ctx->gif) {
                lv_timer_pause(((lv_gif_t *)ctx->gif)->timer);
                ctx->gif_active = false;
            }
        } else {
            lv_timer_resume(ctx->timer);
            if (ctx->gif) face_gif_sync(ctx);
        }
    }
}

void ui_face_set_voice_state(lv_obj_t *face, ui_state_t state)
{
    if (face == NULL) return;
    face_ctx_t *ctx = (face_ctx_t *)lv_obj_get_user_data(face);
    if (ctx) ctx->voice = state;
}

void ui_face_set_levels(lv_obj_t *face, int mic_rms, int output_rms)
{
    if (face == NULL) return;
    face_ctx_t *ctx = (face_ctx_t *)lv_obj_get_user_data(face);
    if (ctx == NULL) return;
    if (mic_rms >= 0) ctx->mic_rms = mic_rms > 100 ? 100 : mic_rms;
    if (output_rms >= 0) ctx->output_rms = output_rms > 100 ? 100 : output_rms;
}

void ui_face_set_online(lv_obj_t *face, bool online)
{
    if (face == NULL) return;
    face_ctx_t *ctx = (face_ctx_t *)lv_obj_get_user_data(face);
    if (ctx == NULL || ctx->online == online) return;
    ctx->online = online;
    if (ctx->gif == NULL) {
        lv_obj_set_style_bg_color(ctx->body,
                                  online ? lv_color_hex(0x4D6BFE) : lv_color_hex(0x607784), 0);
        lv_obj_set_style_bg_grad_color(ctx->body,
                                       online ? lv_color_hex(0x25C7B7) : lv_color_hex(0x44545E), 0);
    }
    /* 在线状态只决定显示层，不能改写协议期望情绪。 */
    ctx->display_emotion = online ? ctx->desired_emotion : UI_FACE_SLEEPY;
    ctx->from = ctx->cur;
    ctx->to = s_emotions[ctx->display_emotion];
    if (ctx->gif) {
        face_gif_apply(ctx);
        return;
    }
    lv_anim_del(ctx, emotion_exec);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, ctx);
    lv_anim_set_values(&a, 0, FACE_ANIM_MS);
    lv_anim_set_time(&a, FACE_ANIM_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, emotion_exec);
    lv_anim_start(&a);
}

void ui_face_status_create(void)
{
    if (s_status_face == NULL) {
        s_status_face = ui_face_create(lv_layer_top(), 30);
        lv_obj_set_pos(s_status_face, 4, 4); /* 左上角落，不遮页点和音乐封面 */
    }
}

void ui_face_status_set_state(ui_state_t state) { ui_face_set_voice_state(s_status_face, state); }
void ui_face_status_set_levels(int mic_rms, int output_rms)
{
    ui_face_set_levels(s_status_face, mic_rms, output_rms);
}
void ui_face_status_set_online(bool online) { ui_face_set_online(s_status_face, online); }
void ui_face_status_set_emotion(const char *emotion) { ui_face_set_emotion(s_status_face, emotion); }

void ui_face_status_set_visible(bool visible)
{
    if (s_status_face == NULL) return;
    if (visible) lv_obj_clear_flag(s_status_face, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_status_face, LV_OBJ_FLAG_HIDDEN);
}
