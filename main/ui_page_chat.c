#include "ui_page_chat.h"
#include "ui_theme.h"

#define CHAT_MAX_BUBBLES  20    // 环形缓冲条数
#define CHAT_BAR_CNT      5     // 音量条/声波的竖条数

static lv_obj_t *s_flow = NULL;          // 气泡流容器
static lv_obj_t *s_status_label = NULL;  // 状态文字
static lv_obj_t *s_bars[CHAT_BAR_CNT];   // 聆听音量条 / 说话声波
static lv_obj_t *s_dots[3];              // 思考三点
static lv_obj_t *s_anim_area = NULL;     // 底部 36px 动画区

static ui_state_t s_state = UI_STATE_IDLE;
static int s_rms = 0;
static int s_anim_phase = 0;

/*---------------- 气泡流 ----------------
 * 参考项目的对话气泡：AI=深灰 #262626 白字，用户=白底黑字（白即强调），
 * 12px 圆角、8px 内边距；左右对齐区分说话人，不再用蓝边。 */

void ui_page_chat_add_bubble(const char *text, bool is_ai)
{
    if (s_flow == NULL || text == NULL) return;

    /* 环形缓冲：超过 20 条删最旧 */
    if (lv_obj_get_child_cnt(s_flow) >= CHAT_MAX_BUBBLES) {
        lv_obj_del(lv_obj_get_child(s_flow, 0));
    }

    /* 行容器：整行宽，内部按左右对齐放气泡 */
    lv_obj_t *row = lv_obj_create(s_flow);
    lv_obj_set_size(row, 296, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, is_ai ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_END,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    /* 气泡本体 */
    lv_obj_t *bubble = lv_obj_create(row);
    lv_obj_set_size(bubble, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(bubble, 220, 0);
    lv_obj_set_style_radius(bubble, UI_RADIUS_BTN, 0);
    lv_obj_set_style_pad_all(bubble, 8, 0);
    lv_obj_set_style_border_width(bubble, 0, 0);
    lv_obj_set_style_shadow_width(bubble, 0, 0);
    lv_obj_clear_flag(bubble, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(bubble, is_ai ? UI_COLOR_ROW : UI_COLOR_ACCENT, 0);
    lv_obj_set_style_bg_opa(bubble, LV_OPA_COVER, 0);

    lv_obj_t *lb = lv_label_create(bubble);
    lv_label_set_text(lb, text);
    lv_obj_set_style_text_font(lb, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(lb, is_ai ? UI_COLOR_TEXT : UI_COLOR_ON_ACCENT, 0);
    lv_label_set_long_mode(lb, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lb, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(lb, 204, 0);

    /* 新气泡自动滚到底 */
    lv_obj_update_layout(s_flow);
    lv_obj_scroll_to_y(s_flow, LV_COORD_MAX, LV_ANIM_ON);
}

/*---------------- 底部 36px 状态动画区 ----------------*/

static void anim_timer_cb(lv_timer_t *t)
{
    (void)t;
    s_anim_phase++;

    switch (s_state) {
    case UI_STATE_LISTENING: {
        /* 实时音量条：中间条最高，两边按 RMS 递减衰减 */
        int h = 4 + s_rms * 24 / 100;
        for (int i = 0; i < CHAT_BAR_CNT; i++) {
            int dist = i < 2 ? (2 - i) : (i - 2);
            int bh = h - dist * 4;
            if (bh < 4) bh = 4;
            lv_obj_set_height(s_bars[i], bh);
            lv_obj_set_style_bg_color(s_bars[i], UI_COLOR_LISTEN, 0);
        }
        break;
    }
    case UI_STATE_THINKING:
        /* 三点轮流跳（透明度循环） */
        for (int i = 0; i < 3; i++) {
            bool on = (s_anim_phase % 3) == i;
            lv_obj_set_style_bg_opa(s_dots[i], on ? LV_OPA_COVER : LV_OPA_30, 0);
        }
        break;
    case UI_STATE_SPEAKING: {
        /* 白色声波：正弦摆动 */
        static const int base[CHAT_BAR_CNT] = { 8, 14, 20, 14, 8 };
        for (int i = 0; i < CHAT_BAR_CNT; i++) {
            int bh = base[i] + ((s_anim_phase + i) % 3) * 3;
            if (bh > 26) bh = 26;
            lv_obj_set_height(s_bars[i], bh);
            lv_obj_set_style_bg_color(s_bars[i], UI_COLOR_SPEAK, 0);
        }
        break;
    }
    default:
        break;
    }
}

void ui_page_chat_set_state(ui_state_t s)
{
    s_state = s;
    if (s_anim_area == NULL) return;

    const char *txt = "";
    bool show_bars = false, show_dots = false;
    switch (s) {
    case UI_STATE_LISTENING: txt = "聆听…";    show_bars = true; break;
    case UI_STATE_THINKING:  txt = "思考…";    show_dots = true; break;
    case UI_STATE_SPEAKING:  txt = "回复…";    show_bars = true; break;
    default:                 txt = "";           break;
    }
    lv_label_set_text(s_status_label, txt);
    for (int i = 0; i < CHAT_BAR_CNT; i++) {
        if (show_bars) lv_obj_clear_flag(s_bars[i], LV_OBJ_FLAG_HIDDEN);
        else           lv_obj_add_flag(s_bars[i], LV_OBJ_FLAG_HIDDEN);
    }
    for (int i = 0; i < 3; i++) {
        if (show_dots) lv_obj_clear_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN);
        else           lv_obj_add_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN);
    }
    s_anim_phase = 0;
}

void ui_page_chat_set_rms(int rms)
{
    if (rms < 0) rms = 0;
    if (rms > 100) rms = 100;
    s_rms = rms;
}

void ui_page_chat_create(lv_obj_t *parent)
{
    /* 气泡流：y 0..152，竖向滚动，竖排 flex */
    s_flow = lv_obj_create(parent);
    lv_obj_set_size(s_flow, 320, 152);
    lv_obj_set_pos(s_flow, 0, 0);
    lv_obj_set_style_bg_opa(s_flow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_flow, 0, 0);
    lv_obj_set_style_pad_left(s_flow, 12, 0);
    lv_obj_set_style_pad_right(s_flow, 12, 0);
    lv_obj_set_style_pad_top(s_flow, 4, 0);
    lv_obj_set_style_pad_bottom(s_flow, 4, 0);
    lv_obj_set_style_pad_row(s_flow, 8, 0);
    lv_obj_set_flex_flow(s_flow, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_flow, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_flow, LV_SCROLLBAR_MODE_AUTO);

    /* 状态动画区：去掉整块卡片，只在顶部留 1px 分隔线 */
    lv_obj_t *divider = lv_obj_create(parent);
    lv_obj_set_size(divider, 296, 1);
    lv_obj_set_pos(divider, 12, 154);
    lv_obj_set_style_bg_color(divider, UI_COLOR_ROW, 0);
    lv_obj_set_style_radius(divider, 0, 0);
    lv_obj_set_style_border_width(divider, 0, 0);
    lv_obj_clear_flag(divider, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_anim_area = lv_obj_create(parent);
    lv_obj_set_size(s_anim_area, 320, 36);
    lv_obj_set_pos(s_anim_area, 0, 156);
    lv_obj_set_style_bg_opa(s_anim_area, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_anim_area, 0, 0);
    lv_obj_set_style_pad_all(s_anim_area, 0, 0);
    lv_obj_clear_flag(s_anim_area, LV_OBJ_FLAG_SCROLLABLE);

    s_status_label = lv_label_create(s_anim_area);
    lv_label_set_text(s_status_label, "");
    lv_obj_set_style_text_font(s_status_label, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(s_status_label, UI_COLOR_CAPTION, 0);
    lv_obj_set_pos(s_status_label, 12, 7);

    /* 聆听音量条/说话声波：5 根竖条，底部对齐 */
    for (int i = 0; i < CHAT_BAR_CNT; i++) {
        s_bars[i] = lv_obj_create(s_anim_area);
        lv_obj_set_size(s_bars[i], 4, 4);
        lv_obj_align(s_bars[i], LV_ALIGN_BOTTOM_LEFT, 224 + i * 11, -8);
        lv_obj_set_style_radius(s_bars[i], 2, 0);
        lv_obj_set_style_border_width(s_bars[i], 0, 0);
        lv_obj_add_flag(s_bars[i], LV_OBJ_FLAG_HIDDEN);
    }

    /* 思考三点 */
    for (int i = 0; i < 3; i++) {
        s_dots[i] = lv_obj_create(s_anim_area);
        lv_obj_set_size(s_dots[i], 6, 6);
        lv_obj_set_pos(s_dots[i], 236 + i * 14, 15);
        lv_obj_set_style_radius(s_dots[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_dots[i], UI_COLOR_THINK, 0);
        lv_obj_set_style_border_width(s_dots[i], 0, 0);
        lv_obj_add_flag(s_dots[i], LV_OBJ_FLAG_HIDDEN);
    }

    lv_timer_create(anim_timer_cb, 120, NULL);

    /* 预置两条假对话，演示气泡样式 */
    ui_page_chat_add_bubble("空调已开，要调低一点吗？", true);
    ui_page_chat_add_bubble("有点热", false);
}
