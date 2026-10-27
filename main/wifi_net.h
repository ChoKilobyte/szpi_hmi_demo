#pragma once

/*
 * wifi_net —— Wi-Fi station（NVS 持久化凭据 + 指数退避重连）+ SNTP 对时
 *
 * 状态变化不直接碰 UI，一律投意图总线（INTENT_NET_UP / INTENT_NET_DOWN /
 * INTENT_TIME_SYNCED），由 mainTask 的路由器转成 ui_evt，保持「外设→意图→UI」
 * 的单向纪律。SSID/密码默认值走 Kconfig（见 main/Kconfig.projbuild）。
 */

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool   connected;     // 已连上 AP 且拿到 IP
    bool   time_synced;   // SNTP 已同步（系统时间可用）
    char   ssid[33];      // 实际连上的 SSID
    char   ip[16];        // 点分十进制，未连接时 "0.0.0.0"
    int8_t rssi;          // dBm
} wifi_net_status_t;

/* 初始化 NVS / netif / event loop / Wi-Fi station 并开始连接（异步，不阻塞） */
esp_err_t wifi_net_start(void);

/* 当前状态快照（任意任务可调，内部加锁） */
void wifi_net_get_status(wifi_net_status_t *out);

bool wifi_net_is_connected(void);
bool wifi_net_time_synced(void);

#ifdef __cplusplus
}
#endif
