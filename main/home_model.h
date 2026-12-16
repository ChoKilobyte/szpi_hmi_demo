#pragma once

/*
 * home_model —— 首页只读业务快照（《架构_功能接入新UI》§5.1 / DSH-02）
 *
 * 线程边界：
 *   - MQTT/HTTP 服务任务：解析完固定大小字段后，一次性提交快照；
 *   - mainTask / LVGL：只调用 home_model_copy() 复制，不持有内部指针；
 *   - 锁内只做 memcpy 和字段更新，不打印、不解析、不做网络 I/O。
 *
 * 快照里的字符串都是定长数组，禁止把 cJSON 节点、socket 或 MQTT payload
 * 的指针带出服务任务。
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HOME_DEVICE_SLOTS       3
#define HOME_DEVICE_NAME_MAX    96
#define HOME_DEVICE_TYPE_MAX    16
#define HOME_COMFORT_MAX        24

/* environment.valid_mask */
#define HOME_ENV_TEMPERATURE    0x01
#define HOME_ENV_HUMIDITY       0x02
#define HOME_ENV_LIGHT          0x04
#define HOME_ENV_SMOKE          0x08
#define HOME_ENV_FEELS_LIKE     0x10
#define HOME_ENV_COMFORT        0x20

typedef enum {
    HOME_SERVICE_UNKNOWN = 0,
    HOME_SERVICE_ONLINE,
    HOME_SERVICE_OFFLINE,
} home_service_state_t;

typedef struct {
    uint8_t valid_mask;             /* 见 HOME_ENV_*；缺字段不默认成 0 */
    bool smoke;
    bool partial;                   /* butler/mijia 声明本轮字段不完整 */
    bool all_zero;                  /* HTTP 200 但六项全 0：不能称“新鲜” */
    float temperature;
    float humidity;
    float light;
    float feels_like;
    char comfort[HOME_COMFORT_MAX];
    int64_t received_ms;            /* 本地单调接收时间，0=从未 */
    int64_t source_ts;              /* 可选设备/服务端 ts，0=未知 */
} home_environment_t;

typedef struct {
    bool present;
    bool power_known;               /* false = 未回读/未知，不能当 off */
    bool power;                     /* UI 显示值：confirmed，或 pending 期间的 provisional */
    bool confirmed_known;           /* 最近一次 sensor 回读的 power 是否有效 */
    bool confirmed_power;           /* 最近一次 sensor 回读值（error 回退目标） */
    bool pending;                   /* 有一条用户命令在途/待回读 */
    bool awaiting_readback;         /* bridge done 但 sensor 尚未回读 */
    bool desired;                   /* pending 的目标 power */
    uint32_t generation;            /* 设备所在快照代际（命令校验用） */
    char name[HOME_DEVICE_NAME_MAX];/* 完整名称，命令只能用这个 */
    char type[HOME_DEVICE_TYPE_MAX];
} home_device_t;

typedef struct {
    home_service_state_t wifi;
    home_service_state_t mqtt;
    home_service_state_t butler;
    home_service_state_t bridge;
    int64_t mqtt_last_success_ms;
    int64_t butler_last_success_ms;
    int64_t bridge_last_seen_ms;
    int64_t last_error_ms;
} home_health_t;

typedef struct {
    uint32_t generation;
    home_environment_t environment;
    home_device_t devices[HOME_DEVICE_SLOTS];
    home_health_t health;
} home_snapshot_t;

void home_model_init(void);

/* 锁内整体复制，返回 generation；out 不允许为 NULL。 */
uint32_t home_model_copy(home_snapshot_t *out);
uint32_t home_model_generation(void);

/* 服务健康（Wi-Fi/MQTT/butler/bridge 完全解耦）。 */
void home_model_set_wifi(bool online);
void home_model_set_mqtt(bool online);
void home_model_set_bridge(const char *status, const char *error);
void home_model_set_butler_result(bool ok, bool all_zero);

/* 原子提交：一次锁内替换环境字段，或环境+设备列表一起替换。 */
void home_model_apply_environment(const home_environment_t *env);
void home_model_apply_sensor(const home_environment_t *env,
                             const home_device_t *devices, int count,
                             bool devices_present, int64_t source_ts);

/* 米家命令状态。pending 在 publish 成功后由服务层设置；失败回退 confirmed。 */
bool home_model_device_pending(int slot, uint32_t generation, bool desired);
void home_model_device_command_done(int slot);
void home_model_device_command_error(int slot);
void home_model_device_command_timeout(int slot);
void home_model_device_command_unknown(void);

/* LVGL 侧只读辅助：取某行用于点击的完整 name/generation。 */
bool home_model_device_peek(int slot, home_device_t *out);

#ifdef __cplusplus
}
#endif
