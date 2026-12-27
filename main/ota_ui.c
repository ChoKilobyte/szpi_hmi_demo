#include "ota_ui.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_system.h"
#include "lvgl.h"
#include "ota_manager.h"
#include "ui_fonts.h"

static const char *TAG = "ota_ui";

/* 青花瓷主题 token（与 ui_qh_draw.h 中 QH_* 设计稿换算值一致）。 */
#define OTA_COL_BG          lv_color_hex(0xF7F5F0)  /* 白瓷底 */
#define OTA_COL_BLUE        lv_color_hex(0x2255A4)  /* 主钴蓝 */
#define OTA_COL_BLUE_DEEP   lv_color_hex(0x16386E)  /* 深青花蓝文字 */
#define OTA_COL_BLUE_MID    lv_color_hex(0x3F6FB0)
#define OTA_COL_BLUE_LIGHT  lv_color_hex(0xA9C1DF)  /* 禁用态 */
#define OTA_COL_BLUE_WASH   lv_color_hex(0xE9EFF8)
#define OTA_COL_INK         lv_color_hex(0x1D2733)
#define OTA_COL_INK2        lv_color_hex(0x556274)
#define OTA_COL_TRACK       lv_color_hex(0xE4E9F1)
#define OTA_COL_ERROR       lv_color_hex(0xB23A2F)

#define OTA_PANEL_W   320
#define OTA_PANEL_H   240
#define OTA_MARGIN_X  12
#define OTA_CONTENT_W (OTA_PANEL_W - OTA_MARGIN_X * 2)

#define OTA_BTN_W     74
#define OTA_BTN_H     38
#define OTA_BTN_Y     194
#define OTA_BTN_GAP   4

static lv_obj_t *s_root;
static lv_obj_t *s_info_label;
static lv_obj_t *s_status_label;
static lv_obj_t *s_notes_label;
static lv_obj_t *s_bar_fill;
static lv_obj_t *s_btn_check;
static lv_obj_t *s_btn_dl;
static lv_obj_t *s_btn_act;
static lv_obj_t *s_btn_close;
static lv_obj_t *s_lbl_check;
static lv_obj_t *s_lbl_dl;
static lv_obj_t *s_lbl_act;
static lv_obj_t *s_lbl_close;
static lv_timer_t *s_timer;

/* 本地操作被拒时的短提示（例如 OTA 管理器尚未初始化或当前忙碌）。 */
static char s_local_msg[112];
static uint32_t s_local_msg_until;

static void set_local_msg(const char *msg)
{
    strncpy(s_local_msg, msg ? msg : "", sizeof(s_local_msg) - 1);
    s_local_msg[sizeof(s_local_msg) - 1] = '\0';
    s_local_msg_until = lv_tick_get() + 4000;
}

static bool local_msg_valid(void)
{
    if (!s_local_msg[0]) return false;
    if ((int32_t)(lv_tick_get() - s_local_msg_until) >= 0) {
        s_local_msg[0] = '\0';
        return false;
    }
    return true;
}

/* 去掉默认主题样式，避免 320x240（DISP_SMALL）下 card 的 16px 内边距把
 * 子控件整体挤出屏幕；背景/圆角/边框全部显式设置，不依赖当前主题。 */
static void style_flat(lv_obj_t *obj, lv_color_t bg, lv_opa_t opa, int radius)
{
    lv_obj_remove_style_all(obj);
    lv_obj_set_style_bg_color(obj, bg, 0);
    lv_obj_set_style_bg_opa(obj, opa, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_outline_width(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *text, int x, int y,
                            int w, lv_color_t color, lv_label_long_mode_t mode)
{
    lv_obj_t *lbl = lv_label_create(parent);
    if (!lbl) return NULL;
    lv_obj_set_style_text_font(lbl, ui_font_cn(), 0);
    lv_obj_set_style_text_color(lbl, color, 0);
    lv_obj_set_style_text_opa(lbl, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(lbl, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(lbl, 0, 0);
    lv_obj_set_style_pad_all(lbl, 0, 0);
    lv_obj_set_width(lbl, w);
    lv_label_set_long_mode(lbl, mode);
    lv_label_set_text(lbl, text ? text : "");
    lv_obj_set_pos(lbl, x, y);
    return lbl;
}

static lv_obj_t *make_btn(lv_obj_t *parent, int x, const char *text,
                          lv_event_cb_t cb, lv_obj_t **lbl_out)
{
    lv_obj_t *btn = lv_btn_create(parent);
    if (!btn) {
        if (lbl_out) *lbl_out = NULL;
        return NULL;
    }
    style_flat(btn, OTA_COL_BLUE, LV_OPA_COVER, 10);
    lv_obj_set_size(btn, OTA_BTN_W, OTA_BTN_H);
    lv_obj_set_pos(btn, x, OTA_BTN_Y);
    lv_obj_set_style_bg_color(btn, OTA_COL_BLUE_DEEP, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(btn, OTA_COL_BLUE_LIGHT, LV_STATE_DISABLED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_DISABLED);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl = lv_label_create(btn);
    if (lbl) {
        lv_label_set_text(lbl, text ? text : "");
        lv_obj_set_style_text_font(lbl, ui_font_cn(), 0);
        lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
        lv_obj_set_style_text_opa(lbl, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_opa(lbl, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(lbl, 0, 0);
        lv_obj_center(lbl);
    }
    if (lbl_out) *lbl_out = lbl;
    return btn;
}

static void refresh_cb(lv_timer_t *t);

static void request_check(void)
{
    esp_err_t err = ota_manager_request_check();
    if (err == ESP_OK) {
        s_local_msg[0] = '\0';
        ESP_LOGI(TAG, "check requested");
    } else {
        ESP_LOGW(TAG, "check not accepted (%s)", esp_err_to_name(err));
        set_local_msg("检查请求未受理：OTA 状态忙或服务未就绪");
    }
}

static void on_check(lv_event_t *e)
{
    (void)e;
    request_check();
    if (s_root) refresh_cb(NULL);
}

static void on_dl(lv_event_t *e)
{
    (void)e;
    esp_err_t err = ota_manager_start_update();
    if (err == ESP_OK) {
        s_local_msg[0] = '\0';
        ESP_LOGI(TAG, "update requested");
    } else {
        ESP_LOGW(TAG, "start update not accepted (%s)", esp_err_to_name(err));
        set_local_msg("升级请求未受理：当前状态不可升级");
    }
}

static void on_act(lv_event_t *e)
{
    (void)e;
    ota_status_t st;
    memset(&st, 0, sizeof(st));
    ota_manager_get_status(&st);
    if (st.state == OTA_ST_READY_TO_REBOOT) {
        ESP_LOGW(TAG, "user confirmed reboot to apply OTA");
        if (s_lbl_act) lv_label_set_text(s_lbl_act, "重启中");
        esp_restart();
    } else if (st.state == OTA_ST_DOWNLOADING || st.state == OTA_ST_STAGING_ASSETS ||
               st.state == OTA_ST_QUIESCING) {
        ota_manager_request_cancel();
        set_local_msg("已请求取消当前升级");
    }
}

static void on_close(lv_event_t *e)
{
    (void)e;
    if (s_root) lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
}

static const char *state_text(ota_state_t st)
{
    switch (st) {
    case OTA_ST_IDLE: return "空闲 · 点[检查]获取更新";
    case OTA_ST_CHECKING: return "正在检查更新…";
    case OTA_ST_NO_UPDATE: return "已是最新版本";
    case OTA_ST_UPDATE_AVAILABLE: return "发现新版本，可点[升级]";
    case OTA_ST_CHECK_FAILED: return "检查更新失败，请点[重试]";
    case OTA_ST_QUIESCING: return "准备业务静默…";
    case OTA_ST_STAGING_ASSETS: return "正在写入资源包…";
    case OTA_ST_DOWNLOADING: return "正在下载固件";
    case OTA_ST_VERIFYING: return "正在校验镜像哈希";
    case OTA_ST_READY_TO_REBOOT: return "升级已就绪";
    case OTA_ST_FAILED: return "升级未完成，可点[重试]";
    }
    return "未知状态";
}

static void refresh_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_root || lv_obj_has_flag(s_root, LV_OBJ_FLAG_HIDDEN)) return;
    if (!s_info_label || !s_status_label || !s_notes_label || !s_bar_fill) return;

    ota_status_t st;
    memset(&st, 0, sizeof(st));
    ota_manager_get_status(&st);

    char buf[192];
    const char *slot = st.run_slot[0] ? st.run_slot : "-";
    const char *ver = st.running_version[0] ? st.running_version : "-";
    char bank_c = st.asset_bank[0] ? st.asset_bank[0] : '?';
    snprintf(buf, sizeof(buf), "槽:%s  版本:%s  seq:%u  bank:%c",
             slot, ver, (unsigned)st.current_seq, bank_c);
    lv_label_set_text(s_info_label, buf);

    bool busy = st.state == OTA_ST_CHECKING || st.state == OTA_ST_QUIESCING ||
                st.state == OTA_ST_STAGING_ASSETS || st.state == OTA_ST_DOWNLOADING ||
                st.state == OTA_ST_VERIFYING;
    bool failed = st.state == OTA_ST_CHECK_FAILED || st.state == OTA_ST_FAILED;

    if (busy && (st.state == OTA_ST_DOWNLOADING || st.state == OTA_ST_STAGING_ASSETS)) {
        snprintf(buf, sizeof(buf), "%s %u%%", state_text(st.state),
                 (unsigned)st.progress_pct);
    } else if (st.state == OTA_ST_UPDATE_AVAILABLE) {
        if (st.target_version[0]) {
            snprintf(buf, sizeof(buf), "%s\n目标版本 %s (seq %u)", state_text(st.state),
                     st.target_version, (unsigned)st.target_seq);
        } else {
            snprintf(buf, sizeof(buf), "%s\n目标 seq %u", state_text(st.state),
                     (unsigned)st.target_seq);
        }
    } else if (failed) {
        const char *why = st.last_error[0] ? st.last_error : "未知原因，请稍后重试";
        snprintf(buf, sizeof(buf), "%s\n%s", state_text(st.state), why);
    } else if (st.pending_verify) {
        snprintf(buf, sizeof(buf), "新固件首启自检中…");
    } else if (local_msg_valid()) {
        snprintf(buf, sizeof(buf), "%s", s_local_msg);
    } else {
        snprintf(buf, sizeof(buf), "%s", state_text(st.state));
    }
    lv_label_set_text(s_status_label, buf);
    lv_obj_set_style_text_color(s_status_label, failed ? OTA_COL_ERROR : OTA_COL_BLUE_DEEP, 0);

    uint32_t pct = st.progress_pct > 100 ? 100 : st.progress_pct;
    lv_obj_set_width(s_bar_fill, (int)(OTA_CONTENT_W * pct / 100));

    if (st.notes[0] && st.state == OTA_ST_UPDATE_AVAILABLE) {
        lv_label_set_text(s_notes_label, st.notes);
    } else if (failed) {
        lv_label_set_text(s_notes_label, "请检查网络/服务端 manifest 后点[重试]");
    } else if (st.state == OTA_ST_READY_TO_REBOOT) {
        lv_label_set_text(s_notes_label, "可立即重启，或点[稍后重启]");
    } else if (st.pending_verify) {
        lv_label_set_text(s_notes_label, "自检完成前请勿断电");
    } else {
        lv_label_set_text(s_notes_label, "只检查不自动下载，重启需确认");
    }

    bool disable_ops = busy || st.pending_verify;
    if (s_btn_check) {
        if (s_lbl_check) lv_label_set_text(s_lbl_check, failed ? "重试" : "检查");
        if (disable_ops) lv_obj_add_state(s_btn_check, LV_STATE_DISABLED);
        else lv_obj_clear_state(s_btn_check, LV_STATE_DISABLED);
    }

    if (s_btn_dl) {
        if (st.state != OTA_ST_UPDATE_AVAILABLE || disable_ops)
            lv_obj_add_state(s_btn_dl, LV_STATE_DISABLED);
        else
            lv_obj_clear_state(s_btn_dl, LV_STATE_DISABLED);
    }

    if (s_btn_act) {
        if (st.state == OTA_ST_READY_TO_REBOOT) {
            if (s_lbl_act) lv_label_set_text(s_lbl_act, "立即重启");
            lv_obj_clear_state(s_btn_act, LV_STATE_DISABLED);
        } else if (st.state == OTA_ST_DOWNLOADING || st.state == OTA_ST_STAGING_ASSETS ||
                   st.state == OTA_ST_QUIESCING) {
            if (s_lbl_act) lv_label_set_text(s_lbl_act, "取消");
            lv_obj_clear_state(s_btn_act, LV_STATE_DISABLED);
        } else {
            if (s_lbl_act) lv_label_set_text(s_lbl_act, "重启");
            lv_obj_add_state(s_btn_act, LV_STATE_DISABLED);
        }
    }

    if (s_lbl_close) {
        lv_label_set_text(s_lbl_close,
                          st.state == OTA_ST_READY_TO_REBOOT ? "稍后重启" : "关闭");
    }
    (void)s_btn_close;
}

void ota_ui_open(void)
{
    if (!s_root) {
        lv_obj_t *top = lv_layer_top();
        if (!top) top = lv_scr_act();
        if (!top) {
            ESP_LOGE(TAG, "no LVGL parent layer for OTA panel");
            return;
        }
        s_root = lv_obj_create(top);
        if (!s_root) {
            ESP_LOGE(TAG, "OTA panel root allocation failed");
            return;
        }
        style_flat(s_root, OTA_COL_BG, LV_OPA_COVER, 0);
        lv_obj_set_pos(s_root, 0, 0);
        lv_obj_set_size(s_root, OTA_PANEL_W, OTA_PANEL_H);
        lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *title = make_label(s_root, "系统更新", OTA_MARGIN_X, 6,
                                     OTA_CONTENT_W, OTA_COL_BLUE_DEEP, LV_LABEL_LONG_CLIP);
        (void)title;

        s_info_label = make_label(s_root, "槽:-  版本:-  seq:0  bank:-",
                                  OTA_MARGIN_X, 32, OTA_CONTENT_W,
                                  OTA_COL_INK, LV_LABEL_LONG_WRAP);

        lv_obj_t *bar_bg = lv_obj_create(s_root);
        if (bar_bg) {
            style_flat(bar_bg, OTA_COL_TRACK, LV_OPA_COVER, 4);
            lv_obj_set_size(bar_bg, OTA_CONTENT_W, 8);
            lv_obj_set_pos(bar_bg, OTA_MARGIN_X, 82);
            lv_obj_clear_flag(bar_bg, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
            s_bar_fill = lv_obj_create(bar_bg);
            if (s_bar_fill) {
                style_flat(s_bar_fill, OTA_COL_BLUE, LV_OPA_COVER, 4);
                lv_obj_set_size(s_bar_fill, 0, 8);
                lv_obj_set_pos(s_bar_fill, 0, 0);
                lv_obj_clear_flag(s_bar_fill,
                                  LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
            }
        }

        s_status_label = make_label(s_root, "空闲", OTA_MARGIN_X, 94,
                                    OTA_CONTENT_W, OTA_COL_BLUE_DEEP, LV_LABEL_LONG_WRAP);
        if (s_status_label) lv_obj_set_height(s_status_label, 44);
        s_notes_label = make_label(s_root, "只检查不自动下载，重启需确认",
                                   OTA_MARGIN_X, 142, OTA_CONTENT_W,
                                   OTA_COL_INK2, LV_LABEL_LONG_WRAP);
        if (s_notes_label) lv_obj_set_height(s_notes_label, 44);

        int bx = 8;
        s_btn_check = make_btn(s_root, bx, "检查", on_check, &s_lbl_check);
        bx += OTA_BTN_W + OTA_BTN_GAP;
        s_btn_dl = make_btn(s_root, bx, "升级", on_dl, &s_lbl_dl);
        bx += OTA_BTN_W + OTA_BTN_GAP;
        s_btn_act = make_btn(s_root, bx, "重启", on_act, &s_lbl_act);
        bx += OTA_BTN_W + OTA_BTN_GAP;
        s_btn_close = make_btn(s_root, bx, "关闭", on_close, &s_lbl_close);

        s_timer = lv_timer_create(refresh_cb, 250, NULL);
        ESP_LOGI(TAG, "OTA settings panel created (%dx%d on lv_layer_top)", OTA_PANEL_W, OTA_PANEL_H);
    }
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_root);
    lv_obj_invalidate(s_root);
    refresh_cb(NULL);
}

bool ota_ui_is_open(void)
{
    return s_root && !lv_obj_has_flag(s_root, LV_OBJ_FLAG_HIDDEN);
}
