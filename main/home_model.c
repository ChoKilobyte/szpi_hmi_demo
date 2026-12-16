#include "home_model.h"

#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "ui_intent.h"

static const char *TAG = "home_model";

static SemaphoreHandle_t s_lock;
static home_snapshot_t s_model;

static inline int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void init_defaults_locked(void)
{
    memset(&s_model, 0, sizeof(s_model));
    s_model.health.wifi = HOME_SERVICE_UNKNOWN;
    s_model.health.mqtt = HOME_SERVICE_UNKNOWN;
    s_model.health.butler = HOME_SERVICE_UNKNOWN;
    s_model.health.bridge = HOME_SERVICE_UNKNOWN;
}

void home_model_init(void)
{
    if (s_lock != NULL) return;
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        ESP_LOGE(TAG, "模型锁创建失败：首页只显示未知状态");
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    init_defaults_locked();
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "home_model ready（固定快照，无动态网络指针）");
}

uint32_t home_model_copy(home_snapshot_t *out)
{
    if (out == NULL) return 0;
    memset(out, 0, sizeof(*out));
    if (s_lock == NULL) {
        init_defaults_locked();
        *out = s_model;
        return out->generation;
    }
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return 0;
    *out = s_model;
    uint32_t gen = s_model.generation;
    xSemaphoreGive(s_lock);
    return gen;
}

uint32_t home_model_generation(void)
{
    if (s_lock == NULL) return 0;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return 0;
    uint32_t gen = s_model.generation;
    xSemaphoreGive(s_lock);
    return gen;
}

static uint32_t commit_locked(void)
{
    s_model.generation++;
    return s_model.generation;
}

static void notify_after_unlock(uint32_t gen)
{
    /* 深度 1 覆盖队列：只携带代际，LVGL 侧自己复制完整快照。 */
    ui_model_notify(gen);
}

void home_model_set_wifi(bool online)
{
    if (s_lock == NULL) return;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return;
    s_model.health.wifi = online ? HOME_SERVICE_ONLINE : HOME_SERVICE_OFFLINE;
    if (!online) {
        s_model.health.mqtt = HOME_SERVICE_OFFLINE;
        s_model.health.bridge = HOME_SERVICE_UNKNOWN;
        s_model.health.butler = HOME_SERVICE_OFFLINE;
    }
    uint32_t gen = commit_locked();
    xSemaphoreGive(s_lock);
    notify_after_unlock(gen);
}

void home_model_set_mqtt(bool online)
{
    if (s_lock == NULL) return;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return;
    s_model.health.mqtt = online ? HOME_SERVICE_ONLINE : HOME_SERVICE_OFFLINE;
    if (online) {
        s_model.health.mqtt_last_success_ms = now_ms();
    } else {
        s_model.health.bridge = HOME_SERVICE_UNKNOWN;
        s_model.health.last_error_ms = now_ms();
    }
    uint32_t gen = commit_locked();
    xSemaphoreGive(s_lock);
    notify_after_unlock(gen);
}

void home_model_set_bridge(const char *status, const char *error)
{
    if (s_lock == NULL) return;
    bool online = status != NULL && strcmp(status, "online") == 0;
    bool error_state = status != NULL && strcmp(status, "error") == 0;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return;
    s_model.health.bridge = online ? HOME_SERVICE_ONLINE
                                  : (error_state ? HOME_SERVICE_OFFLINE
                                                 : HOME_SERVICE_OFFLINE);
    if (online) {
        s_model.health.bridge_last_seen_ms = now_ms();
    } else {
        s_model.health.last_error_ms = now_ms();
        if (error && error[0]) {
            ESP_LOGW(TAG, "bridge %s: %s", status ? status : "?", error);
        }
    }
    uint32_t gen = commit_locked();
    xSemaphoreGive(s_lock);
    notify_after_unlock(gen);
}

void home_model_set_butler_result(bool ok, bool all_zero)
{
    if (s_lock == NULL) return;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return;
    s_model.health.butler = ok ? HOME_SERVICE_ONLINE : HOME_SERVICE_OFFLINE;
    if (ok) {
        s_model.health.butler_last_success_ms = now_ms();
        s_model.environment.all_zero = all_zero;
    } else {
        s_model.health.last_error_ms = now_ms();
    }
    uint32_t gen = commit_locked();
    xSemaphoreGive(s_lock);
    notify_after_unlock(gen);
}

void home_model_apply_environment(const home_environment_t *env)
{
    if (s_lock == NULL || env == NULL) return;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return;
    s_model.environment = *env;
    s_model.health.butler = HOME_SERVICE_ONLINE;
    s_model.health.butler_last_success_ms = env->received_ms ? env->received_ms : now_ms();
    uint32_t gen = commit_locked();
    xSemaphoreGive(s_lock);
    notify_after_unlock(gen);
}

void home_model_apply_sensor(const home_environment_t *env,
                             const home_device_t *devices, int count,
                             bool devices_present, int64_t source_ts)
{
    if (s_lock == NULL) return;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return;

    if (env != NULL) {
        s_model.environment = *env;
        s_model.environment.source_ts = source_ts;
        s_model.health.bridge = HOME_SERVICE_ONLINE;
        s_model.health.bridge_last_seen_ms = env->received_ms ? env->received_ms : now_ms();
    }
    if (devices_present) {
        home_device_t old[HOME_DEVICE_SLOTS];
        memcpy(old, s_model.devices, sizeof(old));
        memset(s_model.devices, 0, sizeof(s_model.devices));
        if (count > HOME_DEVICE_SLOTS) count = HOME_DEVICE_SLOTS;
        for (int i = 0; i < count; i++) {
            home_device_t d = devices[i];
            d.generation = s_model.generation + 1;
            d.confirmed_known = d.power_known;
            d.confirmed_power = d.power;
            d.pending = false;
            d.awaiting_readback = false;
            d.desired = d.power;
            /* 同名设备仍有一条在途命令：sensor 是唯一最终真值。 */
            for (int j = 0; j < HOME_DEVICE_SLOTS; j++) {
                if (!old[j].present || strcmp(old[j].name, d.name) != 0) continue;
                if (old[j].pending) {
                    if (d.power_known && d.power == old[j].desired) {
                        d.pending = false;      /* 回读与目标一致，结束 */
                    } else {
                        d.pending = true;
                        d.awaiting_readback = true;
                        d.desired = old[j].desired;
                        d.power = old[j].desired; /* 保持 pending 目标展示 */
                    }
                }
                break;
            }
            s_model.devices[i] = d;
        }
    }
    /* devices 缺失时保留上一份设备列表，并把可用性标 unknown；
     * 不能把缺失数组解释成“全部 off”。 */
    if (!devices_present) {
        for (int i = 0; i < HOME_DEVICE_SLOTS; i++) {
            if (!s_model.devices[i].present) continue;
            s_model.devices[i].power_known = false;
            s_model.devices[i].pending = false;
            s_model.devices[i].awaiting_readback = false;
        }
        ESP_LOGW(TAG, "sensor 缺 devices：保留名称，power 标 unknown");
    }
    uint32_t gen = commit_locked();
    xSemaphoreGive(s_lock);
    notify_after_unlock(gen);
}

bool home_model_device_pending(int slot, uint32_t generation, bool desired)
{
    if (s_lock == NULL || slot < 0 || slot >= HOME_DEVICE_SLOTS) return false;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return false;
    home_device_t *d = &s_model.devices[slot];
    bool ok = d->present && d->power_known && !d->pending &&
              d->generation == generation;
    uint32_t gen = 0;
    if (ok) {
        d->pending = true;
        d->awaiting_readback = false;
        d->desired = desired;
        d->power = desired;      /* 只在 publish 接受后进入 provisional */
        gen = commit_locked();
    }
    xSemaphoreGive(s_lock);
    if (gen != 0) notify_after_unlock(gen);
    return ok;
}

void home_model_device_command_done(int slot)
{
    if (s_lock == NULL || slot < 0 || slot >= HOME_DEVICE_SLOTS) return;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return;
    home_device_t *d = &s_model.devices[slot];
    uint32_t gen = 0;
    if (d->present && d->pending) {
        d->awaiting_readback = true;   /* done ≠ 已回读；等下一份 sensor */
        d->power = d->desired;
        gen = commit_locked();
    }
    xSemaphoreGive(s_lock);
    if (gen != 0) notify_after_unlock(gen);
}

void home_model_device_command_error(int slot)
{
    if (s_lock == NULL || slot < 0 || slot >= HOME_DEVICE_SLOTS) return;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return;
    home_device_t *d = &s_model.devices[slot];
    uint32_t gen = 0;
    if (d->present) {
        d->pending = false;
        d->awaiting_readback = false;
        d->power = d->confirmed_power;
        d->power_known = d->confirmed_known;
        gen = commit_locked();
    }
    xSemaphoreGive(s_lock);
    if (gen != 0) notify_after_unlock(gen);
}

void home_model_device_command_timeout(int slot)
{
    if (s_lock == NULL || slot < 0 || slot >= HOME_DEVICE_SLOTS) return;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return;
    home_device_t *d = &s_model.devices[slot];
    uint32_t gen = 0;
    if (d->present && d->pending) {
        d->pending = false;
        d->awaiting_readback = false;
        d->power_known = false;     /* 状态待同步，不伪造 off/on */
        gen = commit_locked();
    }
    xSemaphoreGive(s_lock);
    if (gen != 0) notify_after_unlock(gen);
}

void home_model_device_command_unknown(void)
{
    if (s_lock == NULL) return;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return;
    bool changed = false;
    for (int i = 0; i < HOME_DEVICE_SLOTS; i++) {
        home_device_t *d = &s_model.devices[i];
        if (!d->present || !d->pending) continue;
        d->pending = false;
        d->awaiting_readback = false;
        d->power_known = false;
        changed = true;
    }
    uint32_t gen = 0;
    if (changed) gen = commit_locked();
    xSemaphoreGive(s_lock);
    if (gen != 0) notify_after_unlock(gen);
}

bool home_model_device_peek(int slot, home_device_t *out)
{
    if (s_lock == NULL || out == NULL || slot < 0 || slot >= HOME_DEVICE_SLOTS) {
        return false;
    }
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return false;
    *out = s_model.devices[slot];
    xSemaphoreGive(s_lock);
    return out->present;
}
