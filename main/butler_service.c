#include "butler_service.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "home_model.h"
#include "psram_task.h"
#include "wifi_net.h"

static const char *TAG = "butler";

#define BUTLER_BODY_MAX      4096
#define BUTLER_TIMEOUT_MS    5000
#define BUTLER_PERIOD_MS     60000
#define BUTLER_BACKOFF_MIN   5000
#define BUTLER_BACKOFF_MAX   60000

#if CONFIG_FREERTOS_UNICORE
#define BUTLER_CORE 0
#else
#define BUTLER_CORE 1
#endif

typedef struct {
    char *body;
    int len;
    bool overflow;
} http_body_t;

static bool s_started;
static const char *volatile s_host = CONFIG_HMI_CHOBIST_HOST;
static int s_fail_streak;
static bool s_last_ok = true;

static esp_err_t http_event_cb(esp_http_client_event_t *evt)
{
    http_body_t *ctx = (http_body_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        if (ctx == NULL || ctx->overflow) return ESP_OK;
        if (ctx->len + evt->data_len > BUTLER_BODY_MAX) {
            ctx->overflow = true;
            return ESP_OK;
        }
        memcpy(ctx->body + ctx->len, evt->data, evt->data_len);
        ctx->len += evt->data_len;
    }
    return ESP_OK;
}

static void copy_text(char *dst, size_t cap, const char *src)
{
    if (cap == 0) return;
    dst[0] = '\0';
    if (src == NULL) return;
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        /* 不把一个 UTF-8 多字节字符截成半个字节。 */
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool number_item(const cJSON *root, const char *key, float *out)
{
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsNumber(j)) return false;
    double v = j->valuedouble;
    if (!isfinite(v)) return false;
    *out = (float)v;
    return true;
}

/* 成功返回 true；失败保留旧快照，只更新健康位。 */
static bool fetch_once(void)
{
    char url[160];
    snprintf(url, sizeof(url), "http://%s:%d/api/sensors",
             s_host, CONFIG_HMI_HTTP_PORT);

    char *body = heap_caps_malloc(BUTLER_BODY_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (body == NULL) {
        body = heap_caps_malloc(BUTLER_BODY_MAX, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (body == NULL) {
        ESP_LOGW(TAG, "body 缓冲分配失败（%d B），本轮跳过", BUTLER_BODY_MAX);
        home_model_set_butler_result(false, false);
        return false;
    }
    http_body_t ctx = { .body = body, .len = 0, .overflow = false };
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = BUTLER_TIMEOUT_MS,
        .disable_auto_redirect = true,
        .event_handler = http_event_cb,
        .user_data = &ctx,
        .buffer_size = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        heap_caps_free(body);
        home_model_set_butler_result(false, false);
        return false;
    }
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    bool ok = false;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GET /api/sensors 失败：%s", esp_err_to_name(err));
    } else if (status != 200) {
        ESP_LOGW(TAG, "GET /api/sensors HTTP %d", status);
    } else if (ctx.overflow || ctx.len <= 0) {
        ESP_LOGW(TAG, "body 超限/为空（%d B，上限 %d）", ctx.len, BUTLER_BODY_MAX);
    } else {
        cJSON *root = cJSON_ParseWithLength(body, (size_t)ctx.len);
        if (!cJSON_IsObject(root)) {
            ESP_LOGW(TAG, "JSON 非法或不是对象，丢弃整条消息");
        } else {
            home_environment_t env;
            memset(&env, 0, sizeof(env));
            env.received_ms = esp_timer_get_time() / 1000;
            bool any = false;
            if (number_item(root, "temperature", &env.temperature)) {
                env.valid_mask |= HOME_ENV_TEMPERATURE;
                any = true;
            }
            if (number_item(root, "humidity", &env.humidity)) {
                env.valid_mask |= HOME_ENV_HUMIDITY;
                any = true;
            }
            if (number_item(root, "light", &env.light)) {
                env.valid_mask |= HOME_ENV_LIGHT;
                any = true;
            }
            if (number_item(root, "feels_like", &env.feels_like)) {
                env.valid_mask |= HOME_ENV_FEELS_LIKE;
                any = true;
            }
            const cJSON *smoke = cJSON_GetObjectItemCaseSensitive(root, "smoke");
            if (cJSON_IsBool(smoke)) {
                env.smoke = cJSON_IsTrue(smoke);
                env.valid_mask |= HOME_ENV_SMOKE;
                any = true;
            }
            const cJSON *comfort = cJSON_GetObjectItemCaseSensitive(root, "comfort_level");
            if (cJSON_IsString(comfort) && comfort->valuestring) {
                copy_text(env.comfort, sizeof(env.comfort), comfort->valuestring);
                env.valid_mask |= HOME_ENV_COMFORT;
                any = true;
            }
            /* 当前 /api/sensors 没有 ts/fresh；HTTP 200 + 六项全 0 不能当新鲜。 */
            env.all_zero = (env.valid_mask & (HOME_ENV_TEMPERATURE | HOME_ENV_HUMIDITY |
                                              HOME_ENV_LIGHT)) &&
                           env.temperature == 0.0f && env.humidity == 0.0f &&
                           env.light == 0.0f && !env.smoke;
            if (any) {
                home_model_apply_environment(&env);
                ESP_LOGI(TAG, "环境更新：T=%.1f H=%.1f L=%.0f smoke=%d comfort=%s%s",
                         (double)env.temperature, (double)env.humidity,
                         (double)env.light, env.smoke, env.comfort,
                         env.all_zero ? "（全 0，标未知）" : "");
                ok = true;
            } else {
                ESP_LOGW(TAG, "JSON 对象无有效字段，保留旧快照");
            }
        }
        cJSON_Delete(root);
    }

    heap_caps_free(body);
    if (!ok) {
        home_model_set_butler_result(false, false);
    }
    return ok;
}

static void butler_task(void *arg)
{
    (void)arg;
    bool was_connected = false;
    int backoff = BUTLER_BACKOFF_MIN;
    for (;;) {
        bool connected = wifi_net_is_connected();
        if (!connected) {
            if (was_connected) {
                ESP_LOGW(TAG, "Wi-Fi 断开：卡 0 环境转缓存/未知");
                home_model_set_butler_result(false, false);
            }
            was_connected = false;
            s_fail_streak = 0;
            backoff = BUTLER_BACKOFF_MIN;
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        if (!was_connected) {
            was_connected = true;
            backoff = BUTLER_BACKOFF_MIN;
        }
        bool ok = fetch_once();
        if (ok) {
            if (!s_last_ok) ESP_LOGI(TAG, "butler 恢复");
            s_last_ok = true;
            s_fail_streak = 0;
            backoff = BUTLER_BACKOFF_MIN;
            /* 60s 从请求结束起算，避免慢请求叠加。 */
            int waited = 0;
            while (waited < BUTLER_PERIOD_MS && wifi_net_is_connected()) {
                vTaskDelay(pdMS_TO_TICKS(500));
                waited += 500;
            }
        } else {
            if (s_last_ok) ESP_LOGW(TAG, "butler 不可用：卡 0 降级（其他卡不受影响）");
            s_last_ok = false;
            s_fail_streak++;
            int wait = backoff;
            int waited = 0;
            while (waited < wait && wifi_net_is_connected()) {
                vTaskDelay(pdMS_TO_TICKS(500));
                waited += 500;
            }
            backoff *= 2;
            if (backoff > BUTLER_BACKOFF_MAX) backoff = BUTLER_BACKOFF_MAX;
        }
    }
}

bool butler_service_start(void)
{
    if (s_started) return true;
    if (s_host == NULL || s_host[0] == '\0') {
        ESP_LOGW(TAG, "未配置 HMI_CHOBIST_HOST：butler 服务不启动，卡 0 显示时间/环境未知");
        return false;
    }
    BaseType_t ok = hmi_task_create_psram(butler_task, "butler_svc", 6144, NULL, 2,
                                          NULL, BUTLER_CORE);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "butler 任务创建失败");
        return false;
    }
    s_started = true;
    ESP_LOGI(TAG, "butler 服务启动：http://%s:%d/api/sensors（5s/4KiB，60s 周期）",
             s_host, CONFIG_HMI_HTTP_PORT);
    return true;
}
