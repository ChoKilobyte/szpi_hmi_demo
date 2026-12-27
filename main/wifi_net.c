#include "wifi_net.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <sys/time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

#include "psram_task.h"
#include "ui_intent.h"

static const char *TAG = "wifi_net";

#define WIFI_SSID        CONFIG_HMI_WIFI_SSID
#define WIFI_PASSWORD    CONFIG_HMI_WIFI_PASSWORD
#define RECONNECT_MIN_MS CONFIG_HMI_WIFI_RECONNECT_MIN_MS
#define RECONNECT_MAX_MS CONFIG_HMI_WIFI_RECONNECT_MAX_MS
#define SNTP_SERVER1     CONFIG_HMI_SNTP_SERVER1
#define SNTP_SERVER2     CONFIG_HMI_SNTP_SERVER2
#define SNTP_TZ          CONFIG_HMI_SNTP_TZ

/* 2020-09-13 之后的秒数即视为「系统时间已可信」（假时钟上电值远小于它） */
#define UNIX_TIME_MIN_VALID  1600000000L

static esp_netif_t *s_sta_netif = NULL;
static esp_timer_handle_t s_retry_timer = NULL;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static bool s_connected = false;
static bool s_time_synced = false;
static char s_ssid[33] = WIFI_SSID;
static char s_ip[16] = "0.0.0.0";
static int8_t s_rssi = 0;
static int s_backoff_ms = RECONNECT_MIN_MS;

/*---------------- 状态快照 ----------------*/

void wifi_net_get_status(wifi_net_status_t *out)
{
    if (out == NULL) return;
    portENTER_CRITICAL(&s_lock);
    out->connected = s_connected;
    out->time_synced = s_time_synced;
    out->rssi = s_rssi;
    memcpy(out->ssid, s_ssid, sizeof(out->ssid));
    memcpy(out->ip, s_ip, sizeof(out->ip));
    portEXIT_CRITICAL(&s_lock);
}

bool wifi_net_is_connected(void)
{
    portENTER_CRITICAL(&s_lock);
    bool c = s_connected;
    portEXIT_CRITICAL(&s_lock);
    return c;
}

bool wifi_net_time_synced(void)
{
    portENTER_CRITICAL(&s_lock);
    bool c = s_time_synced;
    portEXIT_CRITICAL(&s_lock);
    return c;
}

static void set_connected(bool connected, const char *ip)
{
    portENTER_CRITICAL(&s_lock);
    s_connected = connected;
    if (ip) {
        strncpy(s_ip, ip, sizeof(s_ip) - 1);
        s_ip[sizeof(s_ip) - 1] = '\0';
    }
    portEXIT_CRITICAL(&s_lock);
}

static void set_time_synced(void)
{
    portENTER_CRITICAL(&s_lock);
    if (s_time_synced) {
        portEXIT_CRITICAL(&s_lock);
        return;
    }
    s_time_synced = true;
    portEXIT_CRITICAL(&s_lock);

    /* 时间可信：通知路由器把假时钟换成真实时间（UI 无感切换） */
    intent_post(INTENT_TIME_SYNCED, 0);
}

/*---------------- SNTP ----------------*/

static void sntp_sync_cb(struct timeval *tv)
{
    (void)tv;
    ESP_LOGI(TAG, "SNTP 对时成功");
    set_time_synced();
}

static void sntp_start(void)
{
    if (esp_sntp_enabled()) {
        ESP_LOGI(TAG, "SNTP 已在运行（跳过重复初始化）");
        return;
    }
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, SNTP_SERVER1);
    esp_sntp_setservername(1, SNTP_SERVER2);
    esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);
    esp_sntp_init();
    ESP_LOGI(TAG, "SNTP 启动：%s / %s（时区 %s）", SNTP_SERVER1, SNTP_SERVER2, SNTP_TZ);
}

/*---------------- Wi-Fi 事件 ----------------*/

static void retry_timer_cb(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "重连 Wi-Fi（退避 %d ms 到点）", s_backoff_ms);
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_connect 失败：%s", esp_err_to_name(err));
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            esp_wifi_connect();
            break;

        case WIFI_EVENT_STA_CONNECTED: {
            wifi_event_sta_connected_t *c = (wifi_event_sta_connected_t *)data;
            portENTER_CRITICAL(&s_lock);
            memcpy(s_ssid, c->ssid, c->ssid_len);
            s_ssid[c->ssid_len] = '\0';
            portEXIT_CRITICAL(&s_lock);
            ESP_LOGI(TAG, "已连上 AP '%s'（信道 %d）", s_ssid, c->channel);
            break;
        }

        case WIFI_EVENT_STA_DISCONNECTED: {
            wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
            bool was_connected = wifi_net_is_connected();
            set_connected(false, "0.0.0.0");
            if (was_connected) {
                ESP_LOGW(TAG, "Wi-Fi 断开（reason %d），开始退避重连", d->reason);
                intent_post(INTENT_NET_DOWN, d->reason);
            } else {
                ESP_LOGW(TAG, "Wi-Fi 连接失败（reason %d），%d ms 后重试", d->reason, s_backoff_ms);
            }
            esp_timer_stop(s_retry_timer);   // 幂等：未启动时返回 INVALID_STATE，忽略
            esp_timer_start_once(s_retry_timer, (uint64_t)s_backoff_ms * 1000);
            s_backoff_ms *= 2;
            if (s_backoff_ms > RECONNECT_MAX_MS) {
                s_backoff_ms = RECONNECT_MAX_MS;
            }
            break;
        }

        default:
            break;
        }
        return;
    }

    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)data;
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&evt->ip_info.ip));
        set_connected(true, ip);
        s_backoff_ms = RECONNECT_MIN_MS;

        wifi_ap_record_t ap = {0};
        int8_t rssi = 0;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            rssi = ap.rssi;
        }
        portENTER_CRITICAL(&s_lock);
        s_rssi = rssi;
        portEXIT_CRITICAL(&s_lock);

        ESP_LOGI(TAG, "拿到 IP：%s（SSID '%s'，RSSI %d dBm）", ip, s_ssid, rssi);
        intent_post(INTENT_NET_UP, rssi);
        sntp_start();
    }
}

/*---------------- 监控任务：RSSI 刷新 + 外部对时检测 ----------------*/

static void net_monitor_task(void *arg)
{
    (void)arg;
    bool last_connected = false;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(2000));

        if (wifi_net_is_connected()) {
            wifi_ap_record_t ap = {0};
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                portENTER_CRITICAL(&s_lock);
                s_rssi = ap.rssi;
                portEXIT_CRITICAL(&s_lock);
            }
        }

        /* 只补发「掉线」：上线由 IP_EVENT 处理器负责，避免同一次连接弹两次 Toast */
        bool connected = wifi_net_is_connected();
        if (!connected && last_connected) {
            intent_post(INTENT_NET_DOWN, 0);
        }
        last_connected = connected;

        /* 系统时间被别处（如 AirPlay 的 NTP）设好了也要让 UI 切到真实时钟 */
        time_t now = time(NULL);
        if (!wifi_net_time_synced() && now > UNIX_TIME_MIN_VALID) {
            ESP_LOGI(TAG, "检测到系统时间已有效（%ld），切换真实时钟", (long)now);
            set_time_synced();
        }
    }
}

/*---------------- 启动 ----------------*/

esp_err_t wifi_net_start(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* OTA 回滚到旧固件时可能遇到新版写过的 NVS 版本号：绝不整片擦除，保留配置。 */
        ESP_LOGW(TAG, "NVS 版本号较新（可能回滚自新版固件）：保留 NVS，不执行整片擦除");
    } else if (err == ESP_ERR_NVS_NO_FREE_PAGES) {
        ESP_LOGW(TAG, "NVS 页耗尽，执行整片擦除重建（正常 OTA 回滚不会走此分支）");
        err = nvs_flash_erase();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "NVS 擦除失败：%s", esp_err_to_name(err));
            return err;
        }
        err = nvs_flash_init();
    }
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "nvs_flash_init 失败：%s", esp_err_to_name(err));
        return err;
    }

    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init 失败：%s", esp_err_to_name(err));
        return err;
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop 创建失败：%s", esp_err_to_name(err));
        return err;
    }

    if (s_sta_netif == NULL) {
        s_sta_netif = esp_netif_create_default_wifi_sta();
        if (s_sta_netif == NULL) {
            ESP_LOGE(TAG, "创建 STA netif 失败");
            return ESP_FAIL;
        }
    }

    /* 时区先设好：SNTP 同步完成的那一刻 localtime 就是本地时间 */
    setenv("TZ", SNTP_TZ, 1);
    tzset();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_wifi_init 失败：%s", esp_err_to_name(err));
        return err;
    }

    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              &wifi_event_handler, NULL, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WIFI_EVENT handler 注册失败：%s", esp_err_to_name(err));
        return err;
    }
    err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                              &wifi_event_handler, NULL, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "IP_EVENT handler 注册失败：%s", esp_err_to_name(err));
        return err;
    }

    const esp_timer_create_args_t retry_args = {
        .callback = retry_timer_cb,
        .name = "wifi_retry",
    };
    err = esp_timer_create(&retry_args, &s_retry_timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi 重连定时器创建失败：%s", esp_err_to_name(err));
        return err;
    }

    wifi_config_t wifi_cfg = {0};
    strncpy((char *)wifi_cfg.sta.ssid, WIFI_SSID, sizeof(wifi_cfg.sta.ssid) - 1);
    strncpy((char *)wifi_cfg.sta.password, WIFI_PASSWORD, sizeof(wifi_cfg.sta.password) - 1);
    wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;   /* 允许开放/WPA 时自动放宽 */
    if (strlen(WIFI_PASSWORD) == 0) {
        wifi_cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    }
    wifi_cfg.sta.pmf_cfg.capable = true;
    wifi_cfg.sta.pmf_cfg.required = false;

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_mode 失败：%s", esp_err_to_name(err));
        return err;
    }
    err = esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config 失败：%s", esp_err_to_name(err));
        return err;
    }
    /* AirPlay 音频对抖动敏感：关掉 modem 省电，别让 Wi-Fi 睡进 DTIM */
    err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_ps 失败：%s", esp_err_to_name(err));
        return err;
    }
    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start 失败：%s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Wi-Fi station 启动：SSID '%s'（凭据持久化于 NVS）", WIFI_SSID);

    /* 网络监控很轻（2s 一次），留在 UI 核，别占音频核 */
    if (hmi_task_create_psram(net_monitor_task, "net_mon", 2560, NULL, 4, NULL, 0) != pdPASS) {
        ESP_LOGW(TAG, "net_mon 任务创建失败（RSSI/掉线提示降级，不重启）");
    } else {
        ESP_LOGI("tasks", "net_mon: core=0 prio=4 stack=psram");
    }
    return ESP_OK;
}
