#pragma once

/* ui_page_chat —— 聊天页：气泡流（环形 20 条）+ 底部 36px 状态动画区（§4.2/§3.4） */

#include <stdbool.h>
#include "lvgl.h"
#include "ui_intent.h"

#ifdef __cplusplus
extern "C" {
#endif

void ui_page_chat_create(lv_obj_t *parent);

/* 加一条气泡：is_ai=true → 左对齐深灰白字；false → 右对齐白底黑字 */
void ui_page_chat_add_bubble(const char *text, bool is_ai);

/* 底部状态动画区切换：聆听音量条 / 思考三点 / 说话声波 / 待机隐藏 */
void ui_page_chat_set_state(ui_state_t s);

/* 真实麦克风 RMS（0..100）驱动聆听音量条 */
void ui_page_chat_set_rms(int rms);

#ifdef __cplusplus
}
#endif
