#include "mijia_service.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mqtt_client.h"

#include "home_model.h"
#include "ui_intent.h"
#include "voice_ai.h"
#include "wifi_net.h"

static const char *TAG = "mijia";

#define TOPIC_SENSOR    "home/sensor/mijia"
#define TOPIC_STATUS    "home/status/mijia"
#define TOPIC_COMMAND   "home/command/mijia"
#define TOPIC_RESPONSE  "home/response/mijia"
#define TOPIC_ALERT     "home/alert"
#define TOPIC_ESP32     "home/status/esp32"
#define TOPIC_REPLY     "home/agent/reply"
/* butler 情绪推送：主用 home/agent/emotion（与 home/agent/reply 同族），
 * 同时订阅几个常见别名以兼容服务端配置。 */
#define TOPIC_EMOTION        "home/agent/emotion"
#define TOPIC_EMOTION_ALT1   "home/emotion"
#define TOPIC_EMOTION_ALT2   "home/mood"
#define TOPIC_EMOTION_ALT3   "butler/emotion"

#define MIJIA_PAYLOAD_MAX       (16 * 1024)
#define MIJIA_COMMAND_TIMEOUT_MS (35 * 1000)
/* MQTT 任务栈/缓冲在 PSRAM 后仍可能遇到瞬时分配失败（例如网络刚起来时
 * PSRAM 碎片）：启动失败只降级为离线，周期性重试，绝不 abort 整机。 */
#define MIJIA_MQTT_RETRY_MS     (5 * 1000)

/* R1：MQTT 事件回调跑在 6KB 栈上，sensor 里的设备临时表不能落栈。
 * 32 条留足协议余量，首包时一次性放 PSRAM，进程生命周期内复用。 */
#define MIJIA_PARSED_MAX        32
/* R1：cJSON 默认嵌套上限 1000，递归解析仍可能吃穿 6KB 栈；
 * 本协议最深层只有 object/array 几层，收紧到 16。 */
#define MIJIA_JSON_MAX_DEPTH    16

#if CONFIG_FREERTOS_UNICORE
#define MIJIA_CORE 0
#else
#define MIJIA_CORE 1
#endif

typedef enum {
    SVC_NET_UP = 0,
    SVC_NET_DOWN,
} svc_cmd_t;

typedef struct {
    bool active;
    int slot;
    bool desired;
    int64_t deadline_ms;
    char name[HOME_DEVICE_NAME_MAX];
} pending_cmd_t;

static esp_mqtt_client_handle_t s_client;
static QueueHandle_t s_cmd_q;
static SemaphoreHandle_t s_pending_lock;
static pending_cmd_t s_pending;
static volatile bool s_connected;
static const char *volatile s_host = CONFIG_HMI_CHOBIST_HOST;
static bool s_client_started;
static bool s_started;
static bool s_net_up;
static int64_t s_next_start_retry_ms;
static char s_client_id[64];
static char s_uri[160];
static home_service_state_t s_last_bridge = HOME_SERVICE_UNKNOWN;
static home_device_t *s_sensor_parsed;
static bool s_sensor_parsed_failed;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void mqtt_log_mem(const char *stage)
{
    ESP_LOGI(TAG, "[mem] %s: internal free=%u largest=%u, PSRAM free=%u largest=%u",
             stage,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
}

/* 有界深度预扫描：只统计字符串外的 { / [，超限直接拒绝，避免把深层嵌套
 * 交给 cJSON 递归解析。转义序列按 \" 处理，不会提前结束字符串。 */
static bool json_depth_ok(const char *data, int len)
{
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (int i = 0; i < len; i++) {
        char ch = data[i];
        if (in_string) {
            if (escaped) escaped = false;
            else if (ch == '\\') escaped = true;
            else if (ch == '"') in_string = false;
            continue;
        }
        if (ch == '"') {
            in_string = true;
        } else if (ch == '{' || ch == '[') {
            if (++depth > MIJIA_JSON_MAX_DEPTH) return false;
        } else if ((ch == '}' || ch == ']') && depth > 0) {
            depth--;
        }
    }
    return true;
}

/* 统一解析入口：深度/空包检查 + 必须是 JSON object。 */
static cJSON *parse_mijia_object(const char *data, int len, const char *what)
{
    if (len <= 0 || data == NULL || !json_depth_ok(data, len)) {
        ESP_LOGW(TAG, "%s JSON 为空或嵌套超过 %d 层，丢弃",
                 what, MIJIA_JSON_MAX_DEPTH);
        return NULL;
    }
    cJSON *root = cJSON_ParseWithLength(data, (size_t)len);
    if (root == NULL) {
        ESP_LOGW(TAG, "%s JSON 解析失败，丢弃（%d B）", what, len);
        return NULL;
    }
    if (!cJSON_IsObject(root)) {
        ESP_LOGW(TAG, "%s JSON 非对象，丢弃（%d B）", what, len);
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

static home_device_t *sensor_parsed_buffer(void)
{
    if (s_sensor_parsed != NULL) return s_sensor_parsed;
    if (s_sensor_parsed_failed) return NULL;
    s_sensor_parsed = (home_device_t *)heap_caps_malloc(
        sizeof(home_device_t) * MIJIA_PARSED_MAX,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_sensor_parsed == NULL) {
        s_sensor_parsed_failed = true;
        ESP_LOGE(TAG, "sensor 解析缓冲 PSRAM 分配失败（%u B），devices 将丢弃",
                 (unsigned)(sizeof(home_device_t) * MIJIA_PARSED_MAX));
    }
    return s_sensor_parsed;
}

static bool topic_eq(const esp_mqtt_event_handle_t evt, const char *topic)
{
    size_t n = strlen(topic);
    return evt->topic_len == (int)n && strncmp(evt->topic, topic, n) == 0;
}

static void copy_utf8(char *dst, size_t cap, const char *src)
{
    if (cap == 0) return;
    dst[0] = '\0';
    if (src == NULL) return;
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void publish_esp32_status(const char *status)
{
    if (s_client == NULL || !s_connected) return;
    char payload[48];
    snprintf(payload, sizeof(payload), "{\"status\":\"%s\"}", status);
    int id = esp_mqtt_client_publish(s_client, TOPIC_ESP32, payload, 0, 1, 1);
    if (id < 0) {
        ESP_LOGW(TAG, "发布 home/status/esp32 失败");
    }
}

static void clear_pending(bool notify_unknown)
{
    int slot = -1;
    if (s_pending_lock && xSemaphoreTake(s_pending_lock, portMAX_DELAY) == pdTRUE) {
        if (s_pending.active) {
            slot = s_pending.slot;
            s_pending.active = false;
        }
        xSemaphoreGive(s_pending_lock);
    }
    if (slot >= 0 && notify_unknown) {
        home_model_device_command_unknown();
    }
}

static void handle_sensor(const char *data, int len)
{
    cJSON *root = parse_mijia_object(data, len, "sensor");
    if (root == NULL) return;

    home_environment_t env;
    memset(&env, 0, sizeof(env));
    env.received_ms = now_ms();
    bool env_any = false;
    const struct { const char *key; uint8_t bit; } nums[] = {
        { "temperature", HOME_ENV_TEMPERATURE },
        { "humidity",    HOME_ENV_HUMIDITY },
        { "light",       HOME_ENV_LIGHT },
    };
    for (size_t i = 0; i < sizeof(nums) / sizeof(nums[0]); i++) {
        const cJSON *j = cJSON_GetObjectItemCaseSensitive(root, nums[i].key);
        if (cJSON_IsNumber(j)) {
            env.valid_mask |= nums[i].bit;
            if (nums[i].bit == HOME_ENV_TEMPERATURE) env.temperature = (float)j->valuedouble;
            else if (nums[i].bit == HOME_ENV_HUMIDITY) env.humidity = (float)j->valuedouble;
            else env.light = (float)j->valuedouble;
            env_any = true;
        }
    }
    const cJSON *smoke = cJSON_GetObjectItemCaseSensitive(root, "smoke");
    if (cJSON_IsBool(smoke)) {
        env.smoke = cJSON_IsTrue(smoke);
        env.valid_mask |= HOME_ENV_SMOKE;
        env_any = true;
    }
    const cJSON *partial = cJSON_GetObjectItemCaseSensitive(root, "partial");
    if (cJSON_IsBool(partial)) env.partial = cJSON_IsTrue(partial);
    const cJSON *ts = cJSON_GetObjectItemCaseSensitive(root, "ts");
    int64_t source_ts = cJSON_IsNumber(ts) ? (int64_t)ts->valuedouble : 0;
    env.all_zero = (env.valid_mask &
                    (HOME_ENV_TEMPERATURE | HOME_ENV_HUMIDITY | HOME_ENV_LIGHT)) &&
                   env.temperature == 0.0f && env.humidity == 0.0f &&
                   env.light == 0.0f && !env.smoke;

    const cJSON *devices = cJSON_GetObjectItemCaseSensitive(root, "devices");
    bool devices_present = cJSON_IsArray(devices);
    home_device_t *parsed = devices_present ? sensor_parsed_buffer() : NULL;
    if (devices_present && parsed == NULL) {
        ESP_LOGE(TAG, "sensor devices 解析缓冲不可用，丢弃整条");
        cJSON_Delete(root);
        return;
    }
    int parsed_count = 0;
    bool invalid = false;
    if (devices_present) {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, devices) {
            if (!cJSON_IsObject(item)) {
                invalid = true;
                break;
            }
            const cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
            const cJSON *type = cJSON_GetObjectItemCaseSensitive(item, "type");
            const cJSON *power = cJSON_GetObjectItemCaseSensitive(item, "power");
            if (!cJSON_IsString(name) || !name->valuestring ||
                !cJSON_IsString(type) || !type->valuestring || !cJSON_IsBool(power)) {
                invalid = true;
                break;
            }
            if (parsed_count >= MIJIA_PARSED_MAX) continue;
            home_device_t *d = &parsed[parsed_count];
            memset(d, 0, sizeof(*d));
            d->present = true;
            d->power_known = true;
            d->power = cJSON_IsTrue(power);
            d->confirmed_known = true;
            d->confirmed_power = d->power;
            d->desired = d->power;
            copy_utf8(d->name, sizeof(d->name), name->valuestring);
            copy_utf8(d->type, sizeof(d->type), type->valuestring);
            if (d->name[0] == '\0') {
                invalid = true;
                break;
            }
            parsed_count++;
        }
    }
    if (invalid) {
        ESP_LOGW(TAG, "sensor devices[] 字段类型错误，丢弃整条");
        cJSON_Delete(root);
        return;
    }

    /* 配置了精确名称时按配置顺序取；全空时按 snapshot 顺序取前三个。 */
    home_device_t selected[HOME_DEVICE_SLOTS];
    memset(selected, 0, sizeof(selected));
    const char *preferred[HOME_DEVICE_SLOTS] = {
        CONFIG_HMI_MIJIA_DEVICE_1,
        CONFIG_HMI_MIJIA_DEVICE_2,
        CONFIG_HMI_MIJIA_DEVICE_3,
    };
    bool has_preferred = false;
    for (int i = 0; i < HOME_DEVICE_SLOTS; i++) {
        if (preferred[i][0]) has_preferred = true;
    }
    if (devices_present) {
        if (has_preferred) {
            int out = 0;
            for (int p = 0; p < HOME_DEVICE_SLOTS; p++) {
                if (!preferred[p][0]) continue;
                for (int i = 0; i < parsed_count; i++) {
                    if (strcmp(parsed[i].name, preferred[p]) == 0) {
                        selected[out++] = parsed[i];
                        break;
                    }
                }
            }
        } else {
            int out = 0;
            for (int i = 0; i < parsed_count && out < HOME_DEVICE_SLOTS; i++) {
                selected[out++] = parsed[i];
            }
        }
    }

    if (!env_any && !devices_present) {
        ESP_LOGW(TAG, "sensor 无任一已知字段，丢弃");
        cJSON_Delete(root);
        return;
    }
    /* Y3：只带 devices 的快照不是“环境归零”。env_any==false 时沿用上一份
     * 环境值，仅刷新 received_ms 与 bridge 在线状态，避免首页温湿度被清零。 */
    int64_t applied_ts = source_ts;
    if (!env_any) {
        home_snapshot_t prev;
        home_model_copy(&prev);
        env = prev.environment;
        env.received_ms = now_ms();
        applied_ts = prev.environment.source_ts;
        ESP_LOGI(TAG, "sensor 无环境字段：保留上次环境，仅刷新接收时间");
    }
    home_model_apply_sensor(&env, selected, HOME_DEVICE_SLOTS,
                            devices_present, applied_ts);
    ESP_LOGI(TAG, "sensor: T=%.1f H=%.1f L=%.0f smoke=%d devices=%s(%d) partial=%d env_keep=%d",
             (double)env.temperature, (double)env.humidity, (double)env.light,
             env.smoke, devices_present ? "present" : "missing", parsed_count,
             env.partial, !env_any);
    cJSON_Delete(root);
}

static void handle_status(const char *data, int len)
{
    cJSON *root = parse_mijia_object(data, len, "status");
    if (root == NULL) return;
    const cJSON *status = cJSON_GetObjectItemCaseSensitive(root, "status");
    const cJSON *error = cJSON_GetObjectItemCaseSensitive(root, "error");
    const char *st = cJSON_IsString(status) ? status->valuestring : "offline";
    const char *err = cJSON_IsString(error) ? error->valuestring : NULL;
    home_model_set_bridge(st, err);
    bool online = strcmp(st, "online") == 0;
    if (!online) {
        clear_pending(true);
        if (s_last_bridge == HOME_SERVICE_ONLINE) {
            ui_post_evt(UI_EVT_TOAST, 0, "米家桥离线");
        }
    } else if (s_last_bridge != HOME_SERVICE_ONLINE) {
        ESP_LOGI(TAG, "米家桥 online，等待下一份 sensor 回读");
    }
    s_last_bridge = online ? HOME_SERVICE_ONLINE : HOME_SERVICE_OFFLINE;
    cJSON_Delete(root);
}

static const char *response_text(const char *error)
{
    if (error == NULL) return "控制失败";
    if (strcmp(error, "device_not_found") == 0) return "未找到设备";
    if (strcmp(error, "no_power_prop") == 0) return "设备不支持开关";
    if (strcmp(error, "unsupported_action") == 0) return "不支持该操作";
    return "控制失败";
}

static void handle_response(const char *data, int len)
{
    cJSON *root = parse_mijia_object(data, len, "response");
    if (root == NULL) return;
    const cJSON *dev = cJSON_GetObjectItemCaseSensitive(root, "device");
    const cJSON *matched = cJSON_GetObjectItemCaseSensitive(root, "matched_device");
    const cJSON *action = cJSON_GetObjectItemCaseSensitive(root, "action");
    const cJSON *status = cJSON_GetObjectItemCaseSensitive(root, "status");
    const cJSON *error = cJSON_GetObjectItemCaseSensitive(root, "error");
    const char *device = cJSON_IsString(dev) ? dev->valuestring : "";
    const char *matched_name = cJSON_IsString(matched) ? matched->valuestring : "";
    const char *act = cJSON_IsString(action) ? action->valuestring : "";
    const char *st = cJSON_IsString(status) ? status->valuestring : "";
    const char *err = cJSON_IsString(error) ? error->valuestring : NULL;

    bool matched_pending = false;
    int slot = -1;
    bool desired = false;
    if (s_pending_lock && xSemaphoreTake(s_pending_lock, portMAX_DELAY) == pdTRUE) {
        if (s_pending.active &&
            (strcmp(s_pending.name, device) == 0 ||
             (matched_name[0] && strcmp(s_pending.name, matched_name) == 0)) &&
            ((s_pending.desired && strcmp(act, "on") == 0) ||
             (!s_pending.desired && strcmp(act, "off") == 0))) {
            matched_pending = true;
            slot = s_pending.slot;
            desired = s_pending.desired;
            s_pending.active = false;
        }
        xSemaphoreGive(s_pending_lock);
    }
    if (!matched_pending) {
        ESP_LOGW(TAG, "迟到/不匹配回执忽略：device=%s action=%s status=%s",
                 device, act, st);
        cJSON_Delete(root);
        return;
    }
    if (strcmp(st, "done") == 0) {
        home_model_device_command_done(slot);
        ESP_LOGI(TAG, "命令回执 done：slot=%d %s -> %s（等 sensor 回读）",
                 slot, device, desired ? "on" : "off");
        ui_post_evt(UI_EVT_DEVICE_RESULT, 1, "已执行");
    } else {
        const char *text = response_text(err);
        home_model_device_command_error(slot);
        ESP_LOGW(TAG, "命令回执 error：slot=%d error=%s", slot, err ? err : "?");
        ui_post_evt(UI_EVT_DEVICE_RESULT, 0, text);
    }
    cJSON_Delete(root);
}

static void handle_alert(const char *data, int len)
{
    cJSON *root = parse_mijia_object(data, len, "alert");
    if (root == NULL) return;
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    const cJSON *source = cJSON_GetObjectItemCaseSensitive(root, "source");
    const char *t = cJSON_IsString(type) ? type->valuestring : "";
    const char *s = cJSON_IsString(source) ? source->valuestring : "";
    /* Y4：只有明确的烟雾类型才触发烟雾告警；source==mijia 本身不代表烟雾，
     * 其它类型按普通告警忽略，避免任何米家消息都误报火警。 */
    bool smoke = strcmp(t, "smoke") == 0;
    if (smoke) {
        ESP_LOGW(TAG, "真实 home/alert：type=%s source=%s", t, s);
        intent_post_text(INTENT_ALERT_REAL, 0, "烟雾报警");
    } else {
        ESP_LOGI(TAG, "忽略非烟雾告警：type=%s source=%s", t, s);
    }
    cJSON_Delete(root);
}

static void handle_reply(const char *data, int len)
{
    cJSON *root = parse_mijia_object(data, len, "reply");
    if (root == NULL) return;
    const cJSON *j_user = cJSON_GetObjectItemCaseSensitive(root, "user");
    const cJSON *j_text = cJSON_GetObjectItemCaseSensitive(root, "text");
    const cJSON *j_url = cJSON_GetObjectItemCaseSensitive(root, "tts_url");
    /* 字段类型严格：出现则必须为字符串；未知字段忽略（兼容主动建议的 type 等）。 */
    if ((j_user != NULL && (!cJSON_IsString(j_user) || j_user->valuestring == NULL)) ||
        (j_text != NULL && (!cJSON_IsString(j_text) || j_text->valuestring == NULL)) ||
        (j_url != NULL && (!cJSON_IsString(j_url) || j_url->valuestring == NULL))) {
        ESP_LOGW(TAG, "reply 字段类型错误，丢弃整条");
        cJSON_Delete(root);
        return;
    }
    const char *user = j_user ? j_user->valuestring : "";
    const char *text = j_text ? j_text->valuestring : "";
    const char *url = j_url ? j_url->valuestring : "";
    if (j_url && url[0] == '\0') {
        if (text[0] == '\0') {
            ESP_LOGW(TAG, "reply tts_url 为空且无 text，丢弃");
            cJSON_Delete(root);
            return;
        }
        ESP_LOGW(TAG, "reply tts_url 为空，按文本降级");
        url = "";
    }
    if (text[0] == '\0' && url[0] == '\0') {
        ESP_LOGW(TAG, "reply 既无 text 也无合法 tts_url，丢弃");
        cJSON_Delete(root);
        return;
    }
    ESP_LOGI(TAG, "收到 home/agent/reply：user=%s text_len=%u has_url=%d text=\"%.120s\"",
             user[0] ? user : "(空)", (unsigned)strlen(text),
             url[0] ? 1 : 0, text);
    /* 只做有界复制并投语音事件队列；HTTP/LVGL/I2S 均不在 MQTT 回调里执行。 */
    voice_ai_on_reply(user, text, url);
    cJSON_Delete(root);
}

static void handle_emotion(const char *data, int len)
{
    cJSON *root = parse_mijia_object(data, len, "emotion");
    if (root == NULL) return;
    const cJSON *j_mood = cJSON_GetObjectItemCaseSensitive(root, "mood");
    const cJSON *j_val = cJSON_GetObjectItemCaseSensitive(root, "valence");
    const cJSON *j_ar = cJSON_GetObjectItemCaseSensitive(root, "arousal");
    if (!cJSON_IsString(j_mood) || j_mood->valuestring == NULL ||
        j_mood->valuestring[0] == '\0') {
        ESP_LOGW(TAG, "emotion 缺少合法 mood 字符串，丢弃整条");
        cJSON_Delete(root);
        return;
    }
    float valence = (cJSON_IsNumber(j_val) && isfinite(j_val->valuedouble))
                        ? (float)j_val->valuedouble : 0.0f;
    float arousal = (cJSON_IsNumber(j_ar) && isfinite(j_ar->valuedouble))
                        ? (float)j_ar->valuedouble : 0.0f;
    if (valence > 1.0f) valence = 1.0f;
    if (valence < -1.0f) valence = -1.0f;
    if (arousal > 1.0f) arousal = 1.0f;
    if (arousal < -1.0f) arousal = -1.0f;
    ESP_LOGI(TAG, "收到情绪推送：mood=%s valence=%.2f arousal=%.2f",
             j_mood->valuestring, (double)valence, (double)arousal);
    /* 只做有界复制并投意图；语音互斥与延迟应用由 main.c 路由统一处理。 */
    intent_post2_text(INTENT_MOOD, (int)(valence * 100.0f),
                      (int)(arousal * 100.0f), j_mood->valuestring);
    cJSON_Delete(root);
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_mqtt_event_handle_t evt = (esp_mqtt_event_handle_t)event_data;
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        home_model_set_mqtt(true);
        publish_esp32_status("online");
        esp_mqtt_client_subscribe(s_client, TOPIC_SENSOR, 1);
        esp_mqtt_client_subscribe(s_client, TOPIC_STATUS, 1);
        esp_mqtt_client_subscribe(s_client, TOPIC_RESPONSE, 1);
        esp_mqtt_client_subscribe(s_client, TOPIC_ALERT, 2);
        esp_mqtt_client_subscribe(s_client, TOPIC_REPLY, 1);
        esp_mqtt_client_subscribe(s_client, TOPIC_EMOTION, 1);
        esp_mqtt_client_subscribe(s_client, TOPIC_EMOTION_ALT1, 1);
        esp_mqtt_client_subscribe(s_client, TOPIC_EMOTION_ALT2, 1);
        esp_mqtt_client_subscribe(s_client, TOPIC_EMOTION_ALT3, 1);
        intent_post(INTENT_MQTT_STATE, 1);
        s_last_bridge = HOME_SERVICE_UNKNOWN;
        ESP_LOGI(TAG, "MQTT 已连接：重订阅 sensor/status/response/alert/reply/emotion");
        break;
    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        home_model_set_mqtt(false);
        clear_pending(true);
        intent_post(INTENT_MQTT_STATE, 0);
        if (s_last_bridge != HOME_SERVICE_OFFLINE) {
            ui_post_evt(UI_EVT_TOAST, 0, "米家控制离线");
        }
        s_last_bridge = HOME_SERVICE_OFFLINE;
        ESP_LOGW(TAG, "MQTT 断开：卡 2 降级，不重放命令");
        break;
    case MQTT_EVENT_DATA: {
        if (evt->total_data_len > MIJIA_PAYLOAD_MAX) {
            ESP_LOGW(TAG, "MQTT payload 超限 %d B（上限 %d），丢弃",
                     evt->total_data_len, MIJIA_PAYLOAD_MAX);
            break;
        }
        if (evt->data_len != evt->total_data_len) {
            /* 16KiB 缓冲仍被分片：明确丢包，不解析半份 JSON。 */
            ESP_LOGW(TAG, "MQTT payload 分片（%d/%d），丢弃",
                     evt->data_len, evt->total_data_len);
            break;
        }
        if (topic_eq(evt, TOPIC_SENSOR)) {
            handle_sensor(evt->data, evt->data_len);
        } else if (topic_eq(evt, TOPIC_STATUS)) {
            handle_status(evt->data, evt->data_len);
        } else if (topic_eq(evt, TOPIC_RESPONSE)) {
            handle_response(evt->data, evt->data_len);
        } else if (topic_eq(evt, TOPIC_ALERT)) {
            handle_alert(evt->data, evt->data_len);
        } else if (topic_eq(evt, TOPIC_REPLY)) {
            handle_reply(evt->data, evt->data_len);
        } else if (topic_eq(evt, TOPIC_EMOTION) ||
                   topic_eq(evt, TOPIC_EMOTION_ALT1) ||
                   topic_eq(evt, TOPIC_EMOTION_ALT2) ||
                   topic_eq(evt, TOPIC_EMOTION_ALT3)) {
            handle_emotion(evt->data, evt->data_len);
        }
        break;
    }
    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "MQTT 传输错误（自动重连 2s 起）");
        break;
    default:
        break;
    }
}

static void pending_timeout_check(void)
{
    int slot = -1;
    if (s_pending_lock && xSemaphoreTake(s_pending_lock, 0) == pdTRUE) {
        if (s_pending.active && now_ms() >= s_pending.deadline_ms) {
            slot = s_pending.slot;
            s_pending.active = false;
        }
        xSemaphoreGive(s_pending_lock);
    }
    if (slot >= 0) {
        ESP_LOGW(TAG, "命令 35s 无有效回执：slot=%d 标状态待同步", slot);
        home_model_device_command_timeout(slot);
        ui_post_evt(UI_EVT_DEVICE_RESULT, 0, "状态待同步");
    }
}

static void mqtt_try_start(void)
{
    if (s_client == NULL || s_client_started || !s_net_up) return;

    mqtt_log_mem("mqtt start attempt");
    esp_err_t err = esp_mqtt_client_start(s_client);
    if (err == ESP_OK) {
        s_client_started = true;
        s_next_start_retry_ms = 0;
        ESP_LOGI(TAG, "Wi-Fi up：MQTT 启动并重订阅");
        mqtt_log_mem("mqtt started");
    } else {
        s_client_started = false;
        s_next_start_retry_ms = now_ms() + MIJIA_MQTT_RETRY_MS;
        home_model_set_mqtt(false);
        ESP_LOGW(TAG, "MQTT 启动失败：%s，%d ms 后重试（降级为离线，UI/本地功能不受影响）",
                 esp_err_to_name(err), MIJIA_MQTT_RETRY_MS);
        mqtt_log_mem("mqtt start failed");
    }
}

static void service_task(void *arg)
{
    (void)arg;
    for (;;) {
        svc_cmd_t cmd;
        if (xQueueReceive(s_cmd_q, &cmd, pdMS_TO_TICKS(200)) == pdTRUE) {
            if (cmd == SVC_NET_DOWN) {
                s_net_up = false;
                s_next_start_retry_ms = 0;
                s_connected = false;
                home_model_set_mqtt(false);
                home_model_set_bridge("offline", NULL);
                clear_pending(true);
                if (s_client_started && s_client) {
                    esp_mqtt_client_stop(s_client);
                    s_client_started = false;
                    ESP_LOGW(TAG, "Wi-Fi down：MQTT 停止，pending→unknown");
                }
            } else if (cmd == SVC_NET_UP) {
                s_net_up = true;
                if (s_client != NULL) {
                    if (!s_client_started) {
                        s_next_start_retry_ms = 0;
                        mqtt_try_start();
                    } else {
                        esp_mqtt_client_reconnect(s_client);
                    }
                }
            }
        } else if (s_net_up && !s_client_started && s_client != NULL &&
                   now_ms() >= s_next_start_retry_ms) {
            mqtt_try_start();
        }
        pending_timeout_check();
    }
}

bool mijia_service_start(void)
{
    if (s_started) return true;
    if (s_host == NULL || s_host[0] == '\0') {
        ESP_LOGW(TAG, "未配置 HMI_CHOBIST_HOST：米家 MQTT 不启动，卡 2 显示等待数据");
        return false;
    }
    s_pending_lock = xSemaphoreCreateMutex();
    s_cmd_q = xQueueCreate(8, sizeof(svc_cmd_t));
    if (s_pending_lock == NULL || s_cmd_q == NULL) {
        ESP_LOGE(TAG, "MQTT 服务队列/锁创建失败");
        return false;
    }

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_client_id, sizeof(s_client_id), "%s-%02x%02x%02x",
             CONFIG_HMI_MQTT_CLIENT_ID, mac[3], mac[4], mac[5]);
    snprintf(s_uri, sizeof(s_uri), "mqtt://%s:%d",
             s_host, CONFIG_HMI_MQTT_PORT);

    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = s_uri,
        .credentials.client_id = s_client_id,
        .credentials.username = CONFIG_HMI_MQTT_USERNAME[0] ? CONFIG_HMI_MQTT_USERNAME : NULL,
        .credentials.authentication.password =
            CONFIG_HMI_MQTT_PASSWORD[0] ? CONFIG_HMI_MQTT_PASSWORD : NULL,
        .session.keepalive = 60,
        .session.last_will.topic = TOPIC_ESP32,
        .session.last_will.msg = "{\"status\":\"offline\"}",
        .session.last_will.qos = 1,
        .session.last_will.retain = 1,
        .network.reconnect_timeout_ms = 2000,
        .network.timeout_ms = 10000,
        .buffer.size = MIJIA_PAYLOAD_MAX,
        .buffer.out_size = 1024,
    };
    mqtt_log_mem("mqtt client init");
    s_client = esp_mqtt_client_init(&cfg);
    if (s_client == NULL) {
        ESP_LOGE(TAG, "MQTT client 初始化失败（降级为离线，不阻断开机）");
        mqtt_log_mem("mqtt client init failed");
        return false;
    }
    mqtt_log_mem("mqtt client ready");
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);

    /* MQTT 服务任务只做队列/状态机与 MQTT start/stop，不访问 NVS/Flash，
     * 栈放 PSRAM 以免再挤占内部 RAM；PSRAM 分配失败时回退内部 RAM。 */
    BaseType_t task_ok = xTaskCreatePinnedToCoreWithCaps(
        service_task, "mijia_svc", 4096, NULL, 3, NULL, MIJIA_CORE,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (task_ok != pdPASS) {
        ESP_LOGW(TAG, "mijia_svc PSRAM 栈创建失败，回退内部 RAM");
        task_ok = xTaskCreatePinnedToCore(service_task, "mijia_svc", 4096,
                                          NULL, 3, NULL, MIJIA_CORE);
    }
    if (task_ok != pdPASS) {
        ESP_LOGE(TAG, "mijia 服务任务创建失败");
        mqtt_log_mem("mijia_svc task failed");
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
        return false;
    }
    s_started = true;
    ESP_LOGI(TAG, "米家 MQTT 已配置：%s client_id=%s（%s）",
             s_uri, s_client_id,
             CONFIG_HMI_MQTT_USERNAME[0] ? "auth" : "no-auth");
    if (wifi_net_is_connected()) {
        svc_cmd_t cmd = SVC_NET_UP;
        xQueueSend(s_cmd_q, &cmd, 0);
    }
    return true;
}

void mijia_service_on_net(bool online)
{
    if (!s_started || s_cmd_q == NULL) return;
    svc_cmd_t cmd = online ? SVC_NET_UP : SVC_NET_DOWN;
    xQueueSend(s_cmd_q, &cmd, 0);
}

bool mijia_service_is_connected(void)
{
    return s_started && s_connected;
}

mijia_req_result_t mijia_request_power(int slot, bool desired, uint32_t generation)
{
    if (!s_started || s_client == NULL) return MIJIA_REQ_DISABLED;
    if (!s_connected) return MIJIA_REQ_OFFLINE;

    home_snapshot_t snap;
    home_model_copy(&snap);
    if (snap.health.mqtt != HOME_SERVICE_ONLINE ||
        snap.health.bridge != HOME_SERVICE_ONLINE) {
        return MIJIA_REQ_OFFLINE;
    }
    if (slot < 0 || slot >= HOME_DEVICE_SLOTS) return MIJIA_REQ_NO_DEVICE;
    home_device_t d = snap.devices[slot];
    if (!d.present) return MIJIA_REQ_NO_DEVICE;
    if (d.generation != generation) return MIJIA_REQ_STALE;
    if (!d.power_known) return MIJIA_REQ_NO_STATE;
    if (d.pending) return MIJIA_REQ_PENDING;

    /* 全局一条在途：先占位，publish 失败再释放。 */
    if (xSemaphoreTake(s_pending_lock, portMAX_DELAY) != pdTRUE) return MIJIA_REQ_PENDING;
    if (s_pending.active) {
        xSemaphoreGive(s_pending_lock);
        return MIJIA_REQ_PENDING;
    }
    s_pending.active = true;
    s_pending.slot = slot;
    s_pending.desired = desired;
    s_pending.deadline_ms = now_ms() + MIJIA_COMMAND_TIMEOUT_MS;
    copy_utf8(s_pending.name, sizeof(s_pending.name), d.name);
    xSemaphoreGive(s_pending_lock);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        clear_pending(false);
        return MIJIA_REQ_PUBLISH_FAIL;
    }
    cJSON_AddStringToObject(root, "device", d.name);
    cJSON_AddStringToObject(root, "action", desired ? "on" : "off");
    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (payload == NULL) {
        clear_pending(false);
        return MIJIA_REQ_PUBLISH_FAIL;
    }
    int id = esp_mqtt_client_publish(s_client, TOPIC_COMMAND, payload, 0, 1, 0);
    cJSON_free(payload);
    if (id < 0) {
        clear_pending(false);
        ESP_LOGW(TAG, "发布 home/command/mijia 失败");
        return MIJIA_REQ_PUBLISH_FAIL;
    }
    if (!home_model_device_pending(slot, generation, desired)) {
        clear_pending(false);
        ESP_LOGW(TAG, "publish 后快照代际已变：命令不进入 pending");
        return MIJIA_REQ_STALE;
    }
    ESP_LOGI(TAG, "命令已发布：slot=%d %s -> %s（35s 超时）",
             slot, d.name, desired ? "on" : "off");
    return MIJIA_REQ_OK;
}
