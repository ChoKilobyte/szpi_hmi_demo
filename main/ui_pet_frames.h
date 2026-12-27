#pragma once

/* ui_pet_frames —— 龙娘 P4I 帧组（112×121，P4I1 格式，存放于 LittleFS 当前 bank）。
 * 有界缓存：一次只在 PSRAM 中缓存一个动作组的 4 帧（约 70 KiB），切换组时
 * 读入新组后再释放旧组缓冲。 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const uint8_t *data;
    uint32_t size;
} ui_pet_frame_t;

#define UI_PET_GROUP_IDLE    0
#define UI_PET_GROUP_WAITING 1
#define UI_PET_GROUP_JUMPING 2

/* 返回当前缓存组的 4 帧数组（固定非 NULL；文件读取失败时对应 data=NULL、size=0，
 * 调用方负责跳过解码显示占位）。加载失败 5 秒内不重复读 Flash。 */
const ui_pet_frame_t *ui_pet_frames_group(int group, int *count, int *interval_ms);

#ifdef __cplusplus
}
#endif
