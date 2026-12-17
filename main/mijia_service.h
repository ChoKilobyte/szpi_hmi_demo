#pragma once

/*
 * mijia_service —— 米家桥 MQTT（DSH-05/06）
 *
 * 对齐 mijia_bridge.py 已核实的协议：
 *   subscribe home/sensor/mijia   QoS1（每 60s 快照，非 retain）
 *   subscribe home/status/mijia   QoS1（online/error/offline，LWT offline retain）
 *   publish   home/command/mijia  QoS1（{"device":完整名,"action":"on/off"}）
 *   subscribe home/response/mijia QoS1（done/error，无 request_id、无最终 power）
 *   subscribe home/alert          QoS2（烟雾告警）
 *   publish   home/status/esp32   QoS1（{"status":"online"/"offline"}）
 *
 * 约束：单条 payload 16KiB 上限；全局一条在途命令；35s 超时；
 * response done 后仍等下一份 sensor 回读，不把 done 当最终状态。
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MIJIA_REQ_OK = 0,
    MIJIA_REQ_DISABLED,      /* 未配置 chobist host / 服务未启动 */
    MIJIA_REQ_OFFLINE,       /* MQTT 未连接或 bridge 非 online */
    MIJIA_REQ_PENDING,       /* 已有一条在途命令 */
    MIJIA_REQ_STALE,         /* slot/generation 已变化 */
    MIJIA_REQ_NO_DEVICE,
    MIJIA_REQ_NO_STATE,      /* power 尚未回读 */
    MIJIA_REQ_PUBLISH_FAIL,
} mijia_req_result_t;

bool mijia_service_start(void);

/* mainTask 调用：NET_UP 立即连接/重连；NET_DOWN 只停发布并把 pending 标 unknown。 */
void mijia_service_on_net(bool online);

/* 仅 mainTask 调用。返回 OK 表示命令已发布且模型进入 pending。 */
mijia_req_result_t mijia_request_power(int slot, bool desired, uint32_t generation);

/* 当前 MQTT 是否已连接（语音 PTT 前置检查/诊断）。 */
bool mijia_service_is_connected(void);

#ifdef __cplusplus
}
#endif
