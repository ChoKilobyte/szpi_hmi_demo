#include "ui_status_bar.h"
#include "ui_theme.h"

static lv_obj_t *s_time_label = NULL;
static lv_obj_t *s_vol_label = NULL;
static lv_obj_t *s_id_label = NULL;
static lv_obj_t *s_net_icon = NULL;
static lv_obj_t *s_state_line = NULL;

static ui_state_t s_state = UI_STATE_IDLE;
static bool s_music_playing = false;
static bool s_airplay = false;
static bool s_online = false;
static int s_identity = 0;
static int s_volume = 70;

static const char *const s_id_names[] = { "爸爸", "妈妈", "访客" };

const char *ui_identity_name(int id)
{
    if (id < 0 || id > 2) id = 0;
    return s_id_names[id];
}

/* 状态 → 语义色（保持原状态色约定，饱和度按新色板收敛） */
static lv_color_t state_color(void)
{
    switch (s_state) {
    case UI_STATE_LISTENING: return UI_COLOR_LISTEN;
    case UI_STATE_THINKING:  return UI_COLOR_THINK;
    case UI_STATE_SPEAKING:  return UI_COLOR_SPEAK;
    case UI_STATE_ALERT:     return UI_COLOR_ALERT;
    case UI_STATE_IDLE:
    default:
        /* 本地播放或 AirPlay 会话中 → 音乐紫（「正在出声」的视觉一致） */
        return (s_music_playing || s_airplay) ? UI_COLOR_MUSIC : UI_COLOR_CARD;
    }
}

/* 2px 底线取代原来的 4px 竖条：仍能一眼看出状态，又不抢内容区的注意力 */
static void refresh_state_line(void)
{
    if (s_state_line) {
        lv_obj_set_style_bg_color(s_state_line, state_color(), 0);
    }
}

void ui_status_bar_set_state(ui_state_t s)
{
    s_state = s;
    refresh_state_line();
}

void ui_status_bar_set_music_playing(bool playing)
{
    s_music_playing = playing;
    refresh_state_line();
}

/* 音量图标随档位变化：静音/中/满，右侧只留数字，避免文字拥挤 */
static void refresh_volume(void)
{
    if (s_vol_label == NULL) return;
    const char *sym = (s_volume <= 0)  ? LV_SYMBOL_MUTE
                    : (s_volume <= 50) ? LV_SYMBOL_VOLUME_MID
                                       : LV_SYMBOL_VOLUME_MAX;
    lv_label_set_text_fmt(s_vol_label, "%s  %d", sym, s_volume);
}

void ui_status_bar_set_volume(int vol)
{
    s_volume = vol;
    refresh_volume();
}

void ui_status_bar_set_identity(int id)
{
    s_identity = id;
    if (s_id_label) {
        lv_label_set_text(s_id_label, ui_identity_name(id));
    }
}

/* Wi-Fi 图标：在线白、离线灰（状态色由底部 2px 线承担，保持单色层级） */
void ui_status_bar_set_net(bool online)
{
    s_online = online;
    if (s_net_icon) {
        lv_obj_set_style_text_color(s_net_icon,
                                    online ? UI_COLOR_TEXT : UI_COLOR_TEXT_MUTED, 0);
    }
}

/* AirPlay 会话中：状态色走音乐紫（与本地播放一致），保证「正在出声」的视觉一致 */
void ui_status_bar_set_airplay(bool active)
{
    s_airplay = active;
    refresh_state_line();
}

/* 每秒刷新时间（假时钟自增 / 真实时间读取，见 ui_theme.c） */
static void clock_timer_cb(lv_timer_t *t)
{
    (void)t;
    ui_theme_clock_tick();
    char buf[8];
    ui_theme_clock_str(buf, sizeof(buf));
    lv_label_set_text(s_time_label, buf);
}

/* 点身份名 → 循环切换 爸爸/妈妈/访客（身份纠错入口，§9） */
static void identity_click_cb(lv_event_t *e)
{
    (void)e;
    intent_post(INTENT_IDENTITY_SET, (s_identity + 1) % 3);
}

/* 点音量 → 进设置页 */
static void volume_click_cb(lv_event_t *e)
{
    (void)e;
    intent_post(INTENT_NAV_PAGE, 4);
}

void ui_status_bar_create(lv_obj_t *parent)
{
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_set_size(bar, 320, UI_STATUS_BAR_H);
    lv_obj_set_pos(bar, 0, 0);
    /* 参考项目：黑色 20% 衬底，封面/页面变化时仍能看清状态栏 */
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_20, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    /* 左侧 Wi-Fi 图标：在线白、离线灰 */
    s_net_icon = lv_label_create(bar);
    lv_label_set_text(s_net_icon, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_font(s_net_icon, UI_FONT_NUM_XS, 0);
    lv_obj_set_style_text_color(s_net_icon,
                                s_online ? UI_COLOR_TEXT : UI_COLOR_TEXT_MUTED, 0);
    lv_obj_set_pos(s_net_icon, 8, 4);

    /* 身份（可点击纠错切换） */
    s_id_label = lv_label_create(bar);
    lv_label_set_text(s_id_label, ui_identity_name(s_identity));
    lv_obj_set_style_text_font(s_id_label, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(s_id_label, UI_COLOR_TEXT, 0);
    lv_obj_set_pos(s_id_label, 28, 1);
    lv_obj_add_flag(s_id_label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_id_label, identity_click_cb, LV_EVENT_CLICKED, NULL);

    /* 中间时间：数字用 20 号，信息层级高于两侧 */
    s_time_label = lv_label_create(bar);
    lv_label_set_text(s_time_label, "10:23");
    lv_obj_set_style_text_font(s_time_label, UI_FONT_NUM_S, 0);
    lv_obj_set_style_text_color(s_time_label, UI_COLOR_TEXT, 0);
    lv_obj_align(s_time_label, LV_ALIGN_CENTER, 0, 0);

    /* 右侧音量：图标 + 数值，14 号弱化，点击进设置 */
    s_vol_label = lv_label_create(bar);
    refresh_volume();
    lv_obj_set_style_text_font(s_vol_label, UI_FONT_NUM_XS, 0);
    lv_obj_set_style_text_color(s_vol_label, UI_COLOR_CAPTION, 0);
    lv_obj_align(s_vol_label, LV_ALIGN_RIGHT_MID, -10, 0);
    lv_obj_add_flag(s_vol_label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_vol_label, volume_click_cb, LV_EVENT_CLICKED, NULL);

    /* 状态色：底部 2px 通栏，替代原来占宽的 4px 竖条 */
    s_state_line = lv_obj_create(bar);
    lv_obj_set_size(s_state_line, 320, 2);
    lv_obj_set_pos(s_state_line, 0, UI_STATUS_BAR_H - 2);
    lv_obj_set_style_radius(s_state_line, 0, 0);
    lv_obj_set_style_border_width(s_state_line, 0, 0);
    lv_obj_clear_flag(s_state_line, LV_OBJ_FLAG_SCROLLABLE);
    refresh_state_line();

    /* 时钟每秒自增 */
    lv_timer_create(clock_timer_cb, 1000, NULL);
}
