#pragma once

/* ui_pet_frames —— 龙娘 P4I 帧组（112×121，构建期预缩放，黑底保留）。
 * 一次只解码当前动作的一帧，索引缓冲由 ui_hd_home 复用。 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const uint8_t *data;
    uint32_t size;
} ui_pet_frame_t;

#define UI_PET_IDLE_COUNT    4
#define UI_PET_WAITING_COUNT 4
#define UI_PET_JUMPING_COUNT 4

extern const ui_pet_frame_t ui_pet_idle[UI_PET_IDLE_COUNT];
extern const ui_pet_frame_t ui_pet_waiting[UI_PET_WAITING_COUNT];
extern const ui_pet_frame_t ui_pet_jumping[UI_PET_JUMPING_COUNT];

#ifdef __cplusplus
}
#endif
