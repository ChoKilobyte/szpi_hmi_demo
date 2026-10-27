#include "ui_page_settings.h"
#include <string.h>
#include "ui_theme.h"
#include "ui_intent.h"

static lv_obj_t *s_vol_slider = NULL;
static lv_obj_t *s_vol_val = NULL;
static lv_obj_t *s_bright_val = NULL;
static lv_obj_t *s_id_btns[3] = {0};
static lv_obj_t *s_wifi_row = NULL;
static lv_obj_t *s_ip_row = NULL;
static lv_obj_t *s_auto_sw = NULL;
static lv_obj_t *s_cal_hint = NULL;
static bool s_auto_sync = false;   /* 程序同步开关状态时置位，避免回投意图 */

static int s_volume = 70;
static int s_identity = 0;
static int s_brightness = 100;
static const char *const s_id_names[] = { "爸爸", "妈妈", "访客" };

/* 身份按钮：选中白底黑字，未选深灰白字（白=强调） */
static void id_btn_apply(int i, bool selected)
{
    ui_theme_apply_pill(s_id_btns[i], selected);
    lv_obj_t *lb = lv_obj_get_child(s_id_btns[i], 0);
    if (lb) {
        lv_obj_set_style_text_color(lb,
                                    selected ? UI_COLOR_ON_ACCENT : UI_COLOR_TEXT, 0);
    }
}

/* Wi-Fi 行与关于页 IP：SSID/IP 都由 wifi_net 的真实状态来（离线显示占位） */
void ui_page_settings_set_net(bool online, const char *info)
{
    char ssid[33] = "未连接";
    char ip[16] = "--";
    if (info && info[0]) {
        const char *sep = strchr(info, '|');
        if (sep) {
            int n = (int)(sep - info);
            if (n > (int)sizeof(ssid) - 1) n = sizeof(ssid) - 1;
            memcpy(ssid, info, n);
            ssid[n] = '\0';
            strncpy(ip, sep + 1, sizeof(ip) - 1);
            ip[sizeof(ip) - 1] = '\0';
        } else {
            strncpy(ssid, info, sizeof(ssid) - 1);
        }
    }
    if (!online) {
        strcpy(ssid, "未连接");
        strcpy(ip, "--");
    }
    if (s_wifi_row) {
        lv_label_set_text(s_wifi_row, ssid);
        lv_obj_set_style_text_color(s_wifi_row,
                                    online ? UI_COLOR_TEXT : UI_COLOR_TEXT_MUTED, 0);
    }
    if (s_ip_row) {
        char buf[48];
        lv_snprintf(buf, sizeof(buf), online ? "IP %s" : "离线", ip);
        lv_label_set_text(s_ip_row, buf);
    }
}

/* 自动旋转开关同步（路由器/启动时调用；不触发回投） */
void ui_page_settings_set_auto_rotate(bool on)
{
    if (s_auto_sw == NULL) return;
    s_auto_sync = true;
    if (on) {
        lv_obj_add_state(s_auto_sw, LV_STATE_CHECKED);
    } else {
        lv_obj_clear_state(s_auto_sw, LV_STATE_CHECKED);
    }
    s_auto_sync = false;
}

void ui_page_settings_set_volume(int vol)
{
    if (vol == s_volume) return;
    s_volume = vol;
    if (s_vol_slider == NULL) return;   /* 建页前的早到事件只记状态 */
    lv_slider_set_value(s_vol_slider, vol, LV_ANIM_ON);
    lv_label_set_text_fmt(s_vol_val, "%d", vol);
}

void ui_page_settings_set_identity(int id)
{
    if (id < 0 || id > 2) return;
    s_identity = id;
    if (s_id_btns[0] == NULL) return;   /* 建页前只记状态 */
    for (int i = 0; i < 3; i++) {
        id_btn_apply(i, i == id);
    }
}

static void vol_cb(lv_event_t *e)
{
    int v = lv_slider_get_value(lv_event_get_target(e));
    if (v != s_volume) intent_post(INTENT_VOL_SET, v);
}

static void bright_cb(lv_event_t *e)
{
    int v = lv_slider_get_value(lv_event_get_target(e));
    if (v != s_brightness) {
        s_brightness = v;
        lv_label_set_text_fmt(s_bright_val, "%d", v);
        intent_post(INTENT_BRIGHTNESS_SET, v);   // 路由器直接调 LEDC 背光
    }
}

static void id_btn_cb(lv_event_t *e)
{
    int id = (int)(intptr_t)lv_event_get_user_data(e);
    if (id != s_identity) intent_post(INTENT_IDENTITY_SET, id);
}

/* 自动旋转开关：只投意图，状态由路由器落盘并回推（单一数据源） */
static void auto_rot_cb(lv_event_t *e)
{
    if (s_auto_sync) return;
    bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    intent_post(INTENT_AUTO_ROTATE_SET, on ? 1 : 0);
}

/* 方向校准：把当前姿态记为 0°（路由器负责落盘与 Toast） */
static void orient_cal_cb(lv_event_t *e)
{
    (void)e;
    intent_post(INTENT_ORIENT_CALIBRATE, 0);
}

void ui_page_settings_set_orient_calibrated(bool calibrated)
{
    if (s_cal_hint == NULL) return;
    lv_label_set_text(s_cal_hint, calibrated ? "已校准" : "未校准");
    lv_obj_set_style_text_color(s_cal_hint,
                                calibrated ? UI_COLOR_TEXT : UI_COLOR_TEXT_MUTED, 0);
}

static lv_obj_t *row_label(lv_obj_t *parent, int x, int y, const char *text, lv_color_t color)
{
    lv_obj_t *lb = lv_label_create(parent);
    lv_label_set_text(lb, text);
    lv_obj_set_style_text_font(lb, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(lb, color, 0);
    lv_obj_set_pos(lb, x, y);
    return lb;
}

static lv_obj_t *row_slider(lv_obj_t *parent, int x, int y, int val, int min,
                            lv_event_cb_t cb)
{
    lv_obj_t *sl = lv_slider_create(parent);
    lv_obj_set_size(sl, 160, 8);
    lv_obj_set_pos(sl, x, y);
    lv_slider_set_range(sl, min, 100);
    lv_slider_set_value(sl, val, LV_ANIM_OFF);
    ui_theme_apply_slider(sl);
    lv_obj_add_event_cb(sl, cb, LV_EVENT_VALUE_CHANGED, NULL);
    return sl;
}

static lv_obj_t *row_value(lv_obj_t *parent, int x, int y, int val)
{
    lv_obj_t *lb = lv_label_create(parent);
    lv_label_set_text_fmt(lb, "%d", val);
    lv_obj_set_style_text_font(lb, UI_FONT_NUM_XS, 0);
    lv_obj_set_style_text_color(lb, UI_COLOR_CAPTION, 0);
    lv_obj_set_pos(lb, x, y);
    return lb;
}

void ui_page_settings_create(lv_obj_t *parent)
{
    /* Wi-Fi 行：显示真实 SSID（wifi_net 经意图总线同步） */
    row_label(parent, 12, 4, "WiFi", UI_COLOR_TEXT_MUTED);
    s_wifi_row = row_label(parent, 96, 4, "连接中…", UI_COLOR_CAPTION);

    /* 音量行：真实调 ES8311 */
    row_label(parent, 12, 36, "音量", UI_COLOR_TEXT_MUTED);
    s_vol_slider = row_slider(parent, 96, 42, s_volume, 0, vol_cb);
    s_vol_val = row_value(parent, 264, 34, s_volume);

    /* 亮度行：真实调 LEDC 背光 */
    row_label(parent, 12, 66, "亮度", UI_COLOR_TEXT_MUTED);
    row_slider(parent, 96, 72, s_brightness, 10, bright_cb);
    s_bright_val = row_value(parent, 264, 64, s_brightness);

    /* 身份行 */
    row_label(parent, 12, 96, "身份", UI_COLOR_TEXT_MUTED);
    for (int i = 0; i < 3; i++) {
        lv_obj_t *btn = lv_btn_create(parent);
        lv_obj_set_size(btn, 56, 26);
        lv_obj_set_pos(btn, 96 + i * 64, 94);
        ui_theme_add_press_bounce(btn);
        lv_obj_add_event_cb(btn, id_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *lb = lv_label_create(btn);
        lv_label_set_text(lb, s_id_names[i]);
        lv_obj_set_style_text_font(lb, UI_FONT_CN, 0);
        lv_obj_center(lb);
        s_id_btns[i] = btn;
    }
    ui_page_settings_set_identity(s_identity);

    /* 自动旋转（姿态）+ 方向校准：开关状态与"已校准"由 main 在启动/事件里同步 */
    row_label(parent, 12, 126, "旋转", UI_COLOR_TEXT_MUTED);
    s_auto_sw = lv_switch_create(parent);
    lv_obj_set_size(s_auto_sw, 42, 24);
    lv_obj_set_pos(s_auto_sw, 96, 125);
    ui_theme_apply_switch(s_auto_sw);
    lv_obj_add_event_cb(s_auto_sw, auto_rot_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* 校准按钮：设备摆成"正常方向"后点一下，把当前姿态记为 0° */
    lv_obj_t *cal_btn = lv_btn_create(parent);
    lv_obj_set_size(cal_btn, 64, 26);
    lv_obj_set_pos(cal_btn, 146, 124);
    ui_theme_apply_btn(cal_btn, false);
    lv_obj_set_style_radius(cal_btn, UI_RADIUS_PILL, 0);
    ui_theme_add_press_bounce(cal_btn);
    lv_obj_add_event_cb(cal_btn, orient_cal_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cal_lb = lv_label_create(cal_btn);
    lv_label_set_text(cal_lb, "校准");
    lv_obj_set_style_text_font(cal_lb, UI_FONT_CN, 0);
    lv_obj_set_style_text_color(cal_lb, UI_COLOR_TEXT, 0);
    lv_obj_center(cal_lb);

    /* 未校准时提示：轴向不可假设，建议先校准 */
    s_cal_hint = row_label(parent, 222, 126, "未校准", UI_COLOR_TEXT_MUTED);

    /* 关于（版本 + 真实 IP 合并一行，给上面的开关腾出空间） */
    row_label(parent, 12, 160, "关于", UI_COLOR_TEXT_MUTED);
    s_ip_row = row_label(parent, 96, 160, "离线", UI_COLOR_CAPTION);
}
