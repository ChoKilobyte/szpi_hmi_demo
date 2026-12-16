#include "ui_face.h"

#include <stdlib.h>
#include <string.h>

#include "esp_timer.h"
#include "ui_theme.h"

#define FACE_RING_MARGIN   8
#define FACE_TIMER_MS      60       /* 状态弧/告警抖动限制到约 17fps */

/* 青花瓷四页不再使用 LVGL 鱼脸；告警页仍保留 80px 动态鱼。 */
extern const uint8_t alert_80_gif_start[] asm("_binary_alert_80_gif_start");

static const lv_img_dsc_t s_alert_gif = {
    .header.always_zero = 0,
    .header.w = 0,
    .header.h = 0,
    .header.cf = LV_IMG_CF_RAW,
    .data_size = 0,
    .data = alert_80_gif_start,
};

typedef struct face_ctx {
    lv_obj_t *root;
    lv_obj_t *gif;
    lv_obj_t *ring;
    lv_timer_t *timer;
    struct face_ctx *next;
    int size;
    ui_face_emotion_t desired_emotion;
    ui_face_emotion_t display_emotion;
    ui_state_t voice;
    int mic_rms;
    int output_rms;
    bool online;
    bool gif_active;
    bool ring_style_ready;
    uint32_t ring_color;
    int ring_size;
    int ring_width;
    int ring_obj_opa;
    int arc_opa;
    int root_translate_x;
    int root_translate_y;
} face_ctx_t;

static face_ctx_t *s_faces = NULL;
static bool s_display_off = false;

static bool face_visible(const face_ctx_t *ctx)
{
    const lv_obj_t *obj = ctx->root;
    while (obj) {
        if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) return false;
        obj = lv_obj_get_parent(obj);
    }
    return true;
}

static bool face_gif_visible(const face_ctx_t *ctx)
{
    return !s_display_off && face_visible(ctx);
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

/* 先打开并解出首帧，再发布给 lv_gif；隐藏期间暂停解码节省 CPU。 */
static void face_gif_apply(face_ctx_t *ctx)
{
    lv_gif_t *gif = (lv_gif_t *)ctx->gif;
    gd_GIF *new_gif = gd_open_gif_data(s_alert_gif.data);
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

    lv_img_set_src(ctx->gif, &gif->imgdsc);
    lv_img_cache_invalidate_src(lv_img_get_src(ctx->gif));
    lv_obj_invalidate(ctx->gif);
    face_gif_sync(ctx);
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
    return UI_FACE_NEUTRAL;
}

void ui_face_set_emotion(lv_obj_t *face, const char *emotion)
{
    if (face == NULL) return;
    face_ctx_t *ctx = (face_ctx_t *)lv_obj_get_user_data(face);
    if (ctx == NULL) return;
    ctx->desired_emotion = emotion_from_string(emotion);
    ctx->display_emotion = ctx->online ? ctx->desired_emotion : UI_FACE_SLEEPY;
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
    face_gif_sync(ctx);
    if (!face_gif_visible(ctx)) return;

    int64_t now_ms = esp_timer_get_time() / 1000;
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
        opa = 120;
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

    /* 深色不透明方图由父容器裁成圆形，透明底色避免边缘露出白环。 */
    lv_obj_t *frame = lv_obj_create(ctx->root);
    lv_obj_set_size(frame, size, size);
    lv_obj_set_pos(frame, FACE_RING_MARGIN, FACE_RING_MARGIN);
    lv_obj_set_style_radius(frame, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_clip_corner(frame, true, 0);
    lv_obj_set_style_bg_opa(frame, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(frame, 0, 0);
    lv_obj_set_style_pad_all(frame, 0, 0);
    lv_obj_clear_flag(frame, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    ctx->gif = lv_gif_create(frame);
    lv_obj_clear_flag(ctx->gif, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    face_gif_apply(ctx);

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
    ctx->display_emotion = online ? ctx->desired_emotion : UI_FACE_SLEEPY;
}
