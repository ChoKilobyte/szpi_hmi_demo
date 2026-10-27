/*
 * wifi.c —— airplay 组件的 Wi-Fi 查询垫片
 *
 * 本工程的 Wi-Fi station 由 main/wifi_net.c 独占管理（NVS 凭据 + 指数退避重连
 * + 意图总线通知），AirPlay 组件只需要「读」网络状态来广播 mDNS / 判断能否
 * 起服务。这里不启动第二套 Wi-Fi 栈，只把 wifi.h 的接口映射到 esp_netif/
 * esp_wifi 的只读查询上，保证「一个 Wi-Fi 拥有者」。
 */

#include "wifi.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "settings.h"

static const char *TAG = "wifi_shim";

static esp_netif_t *sta_netif(void)
{
    return esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
}

bool wifi_is_connected(void)
{
    esp_netif_t *netif = sta_netif();
    if (netif == NULL) {
        return false;
    }
    esp_netif_ip_info_t ip = {0};
    if (esp_netif_get_ip_info(netif, &ip) != ESP_OK) {
        return false;
    }
    return ip.ip.addr != 0;
}

bool wifi_wait_connected(uint32_t timeout_ms)
{
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (timeout_ms == 0 || xTaskGetTickCount() < deadline) {
        if (wifi_is_connected()) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    return wifi_is_connected();
}

void wifi_get_mac_str(char *mac_str, size_t len)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(mac_str, len, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

esp_err_t wifi_get_ip_str(char *ip_str, size_t len)
{
    esp_netif_t *netif = sta_netif();
    if (netif == NULL || ip_str == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_netif_ip_info_t ip_info = {0};
    esp_err_t err = esp_netif_get_ip_info(netif, &ip_info);
    if (err == ESP_OK) {
        snprintf(ip_str, len, IPSTR, IP2STR(&ip_info.ip));
    }
    return err;
}

esp_err_t wifi_scan(wifi_ap_record_t **ap_list, uint16_t *ap_count)
{
    /* 本工程不做扫描配网（凭据由 Kconfig 提供），保留接口但不实现 */
    if (ap_list) *ap_list = NULL;
    if (ap_count) *ap_count = 0;
    return ESP_ERR_NOT_SUPPORTED;
}

void wifi_stop(void)
{
    /* Wi-Fi 生命周期归 wifi_net.c 管，AirPlay 侧不参与 */
}

void wifi_init_apsta(const char *ap_ssid, const char *ap_password)
{
    (void)ap_ssid;
    (void)ap_password;
    ESP_LOGW(TAG, "wifi_init_apsta 由 wifi_net.c 接管，忽略调用");
}

void wifi_set_hostname(const char *device_name)
{
    esp_netif_t *netif = sta_netif();
    if (netif == NULL || device_name == NULL) {
        return;
    }
    char hostname[64];
    settings_device_name_to_hostname(device_name, hostname, sizeof(hostname));
    esp_netif_set_hostname(netif, hostname);
}
