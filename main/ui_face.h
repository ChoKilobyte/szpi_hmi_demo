#pragma once

/* ui_face —— DeepSeek 蓝绿胖鱼：情绪造型与语音状态弧正交。 */

#include <stdbool.h>
#include "lvgl.h"
#include "ui_intent.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UI_FACE_NEUTRAL = 0,
    UI_FACE_HAPPY,
    UI_FACE_SAD,
    UI_FACE_SURPRISED,
    UI_FACE_THINKING,
    UI_FACE_SLEEPY,
    UI_FACE_CONFUSED,
} ui_face_emotion_t;

/* size 是鱼身布局基准，根对象额外留 8px 给 4px 状态弧。 */
lv_obj_t *ui_face_create(lv_obj_t *parent, int size);

/* 兼容小智 21 种 emotion 字符串，未识别值回退 neutral；新调用覆盖旧动画。 */
void ui_face_set_emotion(lv_obj_t *face, const char *emotion);
void ui_face_set_voice_state(lv_obj_t *face, ui_state_t state);
void ui_face_set_levels(lv_obj_t *face, int mic_rms, int output_rms);
void ui_face_set_online(lv_obj_t *face, bool online);
void ui_face_set_display_off(bool off);

/* 全局小脸 + 状态弧，建在 layer_top，三页均可见。 */
void ui_face_status_create(void);
void ui_face_status_set_state(ui_state_t state);
void ui_face_status_set_levels(int mic_rms, int output_rms);
void ui_face_status_set_online(bool online);
void ui_face_status_set_emotion(const char *emotion);
void ui_face_status_set_visible(bool visible);

#ifdef __cplusplus
}
#endif
