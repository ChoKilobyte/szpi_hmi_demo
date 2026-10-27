#include "orientation.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "ui_intent.h"

static const char *TAG = "orient";

#define NVS_NS        "hmi"
#define NVS_KEY_AUTO  "auto_rot"
#define NVS_KEY_REF   "orient_ref"   /* 运行时校准基准（0.1° 单位，u16） */

/* 平放判定：|az| ≥ 0.83g（对应倾角 < 34°）时认为设备平放/扣下，不转屏。
 * 立起来（竖着放/手持）时重力落到屏幕平面，才用平面内分量判方向。
 * 量程 ±4g → 8192 LSB/g（与 gesture.c 的 G_ONE 一致）。 */
#define ORI_ONE_G         8192
#define ORI_FLAT_G        (ORI_ONE_G * 83 / 100)   /* 0.83g */
/* 平面内分量下限（约 0.29g）：太小说明姿态模糊，宁可不动 */
#define ORI_MIN_INPLANE   (ORI_ONE_G * 29 / 100)
/* 迟滞：只有落到「该档中心 ±30°」才接受；档与档之间留 30° 死区防抖 */
#define ORI_HYST_DEG      30.0f
/* 防抖：新方向连续稳定 500ms（5 个 10Hz 样本）才确认 */
#define ORI_CONFIRM_MS    500
/* gesture 任务的采样周期 */
#define ORI_SAMPLE_MS     100
/* 加速度一阶低通（10Hz 下 α=0.25 ≈ 0.4s 时间常数）：
 * 校准取的就是"滤波后角度"，抖动不会把基准带偏。 */
#define ORI_FILTER_ALPHA  0.25f

static bool    s_auto = true;
static bool    s_test_mode = false;  /* 自检：忽略真实 IMU，只用合成值 */
static int     s_applied = 0;    /* 显示方向：0 / 180 */
static int     s_detected = -1;  /* 四档分类：0/90/180/270 */
static int     s_cand = -1;      /* 正在计时的候选档 */
static int     s_cand_ms = 0;
static int64_t s_last_log_us = 0;

/* 低通后的加速度（校准与检测都用它） */
static float   s_fax, s_fay, s_faz;
static bool    s_filter_init = false;

/* 运行时校准：s_calibrated=true 时，相对角 = raw - s_ref_deg；
 * 未校准时用编译期偏移（Kconfig，默认 90°）作为等效零点。 */
static bool    s_calibrated = false;
static float   s_ref_deg = 0.0f;

static float orientation_norm_deg(float deg)
{
    while (deg < 0.0f) deg += 360.0f;
    while (deg >= 360.0f) deg -= 360.0f;
    return deg;
}

/*---------------- NVS ----------------*/

static void orientation_nvs_read(void)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    uint8_t v = 1;
    if (nvs_get_u8(nvs, NVS_KEY_AUTO, &v) == ESP_OK) {
        s_auto = (v != 0);
    }
    uint16_t ref_x10 = 0;
    if (nvs_get_u16(nvs, NVS_KEY_REF, &ref_x10) == ESP_OK && ref_x10 < 3600) {
        s_calibrated = true;
        s_ref_deg = (float)ref_x10 / 10.0f;
    }
    nvs_close(nvs);
}

static void orientation_ref_persist(bool calibrated, float ref_deg)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) {
        ESP_LOGW(TAG, "NVS 打开失败，基准只在本运行期有效");
        return;
    }
    if (calibrated) {
        float deg = ref_deg;
        while (deg < 0.0f) deg += 360.0f;
        while (deg >= 360.0f) deg -= 360.0f;
        nvs_set_u16(nvs, NVS_KEY_REF, (uint16_t)(deg * 10.0f + 0.5f) % 3600);
    } else {
        nvs_erase_key(nvs, NVS_KEY_REF);
    }
    nvs_commit(nvs);
    nvs_close(nvs);
}

void orientation_init(void)
{
    /* NVS 可能还没初始化（wifi_net 在更后面才起）——这里先确保可用，
     * 已初始化时 nvs_flash_init() 返回 ESP_ERR_INVALID_STATE，可忽略。 */
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "nvs_flash_init: %s（自动旋转用默认值 ON）", esp_err_to_name(err));
    } else {
        orientation_nvs_read();
    }

    /* 每秒一行的姿态日志保持 DEBUG 级（不污染默认日志），但为本模块显式打开，
     * 现场校准/验证时无需改全局日志级别。 */
    esp_log_level_set(TAG, ESP_LOG_DEBUG);

    ESP_LOGI(TAG,
             "auto=%d calibrated=%d ref=%.1f° (编译期偏移 %d°) flat|az|>=%d "
             "hysteresis=±%.0f° confirm=%dms (0/180 生效，90/270 仅检测)",
             (int)s_auto, (int)s_calibrated,
             s_calibrated ? (double)s_ref_deg
                          : (double)(-(float)CONFIG_HMI_ORIENT_OFFSET_DEG + 360.0f),
             CONFIG_HMI_ORIENT_OFFSET_DEG, ORI_FLAT_G, (double)ORI_HYST_DEG,
             ORI_CONFIRM_MS);
}

void orientation_set_auto(bool on)
{
    if (s_auto == on) {
        return;
    }
    s_auto = on;
    s_cand = -1;
    s_cand_ms = 0;

    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, NVS_KEY_AUTO, on ? 1 : 0);
        nvs_commit(nvs);
        nvs_close(nvs);
    } else {
        ESP_LOGW(TAG, "NVS 打开失败，开关只在本运行期有效");
    }
    ESP_LOGI(TAG, "auto-rotate %s（已存 NVS）", on ? "ON" : "OFF");
}

bool orientation_get_auto(void)
{
    return s_auto;
}

int orientation_get_angle(void)
{
    return s_applied;
}

int orientation_get_detected(void)
{
    return s_detected;
}

bool orientation_is_calibrated(void)
{
    return s_calibrated;
}

float orientation_get_ref(void)
{
    /* 未校准时等效零点是 -offset（因为相对角 = raw + offset） */
    return s_calibrated ? s_ref_deg
                        : orientation_norm_deg(-(float)CONFIG_HMI_ORIENT_OFFSET_DEG);
}

/*---------------- 角度 ----------------*/

/* 平面内重力角（度，0..360）：0° = 相对"零点"的正常竖立，180° = 倒置，
 * 90/270 = 立在短边上（竖屏姿态）。
 * 公式 atan2(ax, -ay) 假设 IMU 的 +Y 指向屏幕上、+X 指向右；本板贴片方向不同，
 * 所以零点不写死——运行时校准（设置页「方向校准」）把当前姿态记为 0°。 */
static float orientation_raw_angle(float ax, float ay)
{
    float angle = atan2f(ax, -ay) * 57.29578f;
    while (angle < 0.0f) angle += 360.0f;
    while (angle >= 360.0f) angle -= 360.0f;
    return angle;
}

/* 相对角：校准后减去基准；未校准用编译期偏移（等效零点 = -offset） */
static float orientation_rel_angle(float raw)
{
    float zero = s_calibrated ? s_ref_deg
                              : -(float)CONFIG_HMI_ORIENT_OFFSET_DEG;
    return orientation_norm_deg(raw - zero);
}

static int orientation_sector(float rel)
{
    /* 45° 一档：0..44→0, 45..134→90, 135..224→180, 225..314→270, 315..359→0 */
    int idx = (int)((rel + 45.0f) / 90.0f);
    return (idx % 4) * 90;
}

/*---------------- 检测 ----------------*/

/* 真正的检测逻辑（自检与正常路径共用） */
static void orientation_process(int ax, int ay, int az)
{
    /* 一阶低通：抑制手抖与 IMU 噪声 */
    if (!s_filter_init) {
        s_fax = (float)ax;
        s_fay = (float)ay;
        s_faz = (float)az;
        s_filter_init = true;
    } else {
        s_fax += ((float)ax - s_fax) * ORI_FILTER_ALPHA;
        s_fay += ((float)ay - s_fay) * ORI_FILTER_ALPHA;
        s_faz += ((float)az - s_faz) * ORI_FILTER_ALPHA;
    }

    float raw = orientation_raw_angle(s_fax, s_fay);
    float rel = orientation_rel_angle(raw);
    int det = orientation_sector(rel);
    float inplane2 = s_fax * s_fax + s_fay * s_fay;

    int64_t now = esp_timer_get_time();
    if (now - s_last_log_us >= 1000000) {
        s_last_log_us = now;
        /* DEBUG 级：现场拿这行核对轴向/校准是否合理 */
        ESP_LOGD(TAG, "ax=%d ay=%d az=%d |raw=%.0f rel=%.0f det=%d applied=%d auto=%d cal=%d",
                 ax, ay, az, (double)raw, (double)rel, det, s_applied, (int)s_auto,
                 (int)s_calibrated);
    }

    if (!s_auto) {
        s_cand = -1;
        s_cand_ms = 0;
        return;
    }

    /* 平放/扣下（|Z| 主导）或姿态太模糊：保持当前方向，交给 FLIP 静音逻辑 */
    if (fabsf(s_faz) >= (float)ORI_FLAT_G ||
        inplane2 < (float)(ORI_MIN_INPLANE * ORI_MIN_INPLANE)) {
        s_cand = -1;
        s_cand_ms = 0;
        return;
    }

    s_detected = det;

    /* 迟滞：落在档中心 ±30° 才接受，否则清空候选（档间死区） */
    float delta = fabsf(rel - (float)det);
    if (delta > 180.0f) {
        delta = 360.0f - delta;
    }
    if (delta > ORI_HYST_DEG) {
        s_cand = -1;
        s_cand_ms = 0;
        return;
    }

    if (det != s_cand) {
        s_cand = det;
        s_cand_ms = 0;
        return;
    }
    s_cand_ms += ORI_SAMPLE_MS;
    if (s_cand_ms < ORI_CONFIRM_MS) {
        return;
    }

    if (det == 0 || det == 180) {
        if (det != s_applied) {
            s_applied = det;
            intent_post(INTENT_ROTATE, det);
            ESP_LOGI(TAG, "rotate -> %d° (rel=%.0f raw=%.0f, 稳定 %dms)", det,
                     (double)rel, (double)raw, ORI_CONFIRM_MS);
        }
    } else if (s_cand_ms == ORI_CONFIRM_MS) {
        /* 竖屏姿态：UI 是固定 320×240 版式，240×320 会裁切，故只检测不应用 */
        ESP_LOGI(TAG, "detected %d°（竖屏姿态，布局不支持）— 保持 %d°", det, s_applied);
    }
}

/* gesture 任务入口：自检期间忽略真实 IMU（合成值直接走 process） */
void orientation_feed(int ax, int ay, int az)
{
    if (s_test_mode) {
        return;
    }
    orientation_process(ax, ay, az);
}

/*---------------- 运行时校准 ----------------*/

esp_err_t orientation_calibrate(void)
{
    if (!s_filter_init) {
        return ESP_ERR_INVALID_STATE;   /* IMU 还没出数 */
    }

    float raw = orientation_raw_angle(s_fax, s_fay);
    s_ref_deg = raw;
    s_calibrated = true;
    s_applied = 0;
    s_cand = -1;
    s_cand_ms = 0;
    s_detected = 0;

    orientation_ref_persist(true, raw);
    intent_post(INTENT_ROTATE, 0);   /* 校准姿态即正向：立即把屏幕摆正 */

    ESP_LOGI(TAG, "方向校准完成：基准=%.1f°（已存 NVS），该姿态即 0°", (double)raw);
    return ESP_OK;
}

void orientation_force_next(void)
{
    int next = (s_applied == 0) ? 180 : 0;
    s_applied = next;
    s_cand = -1;
    s_cand_ms = 0;
    intent_post(INTENT_ROTATE, next);
    ESP_LOGI(TAG, "debug: force rotation -> %d°", next);
}

#if CONFIG_HMI_ORIENT_SELFTEST
/* 按"相对角"合成加速度：raw 角 θ 对应 ax=R·sinθ, ay=-R·cosθ */
static void orientation_test_feed_raw(float deg, int n)
{
    float r = deg * 3.14159265f / 180.0f;
    int ax = (int)lrintf(sinf(r) * 8000.0f);
    int ay = (int)lrintf(-cosf(r) * 8000.0f);
    for (int i = 0; i < n; i++) {
        orientation_process(ax, ay, 0);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/* 合成加速度跑一遍：校准 → 相对角 → 四档 → 平放豁免。
 * 场景按真机数据设计：正常摆放 raw=265，加 90° 偏移后落在 0° 档。 */
static void orientation_selftest_task(void *arg)
{
    (void)arg;
    bool old_cal = s_calibrated;
    float old_ref = s_ref_deg;
    int fails = 0;

    vTaskDelay(pdMS_TO_TICKS(5000));
    ESP_LOGI(TAG, "自检开始：合成加速度验证「校准→相对角→四档→平放豁免」");
    s_test_mode = true;
    vTaskDelay(pdMS_TO_TICKS(200));

    /* 1) 模拟用户在正常摆放姿态点「方向校准」（raw=265，与真机一致） */
    orientation_test_feed_raw(265.0f, 14);
    esp_err_t err = orientation_calibrate();
    int det = orientation_get_detected();
    int app = orientation_get_angle();
    bool ok = (err == ESP_OK) && fabsf(s_ref_deg - 265.0f) < 3.0f &&
              det == 0 && app == 0;
    if (!ok) fails++;
    ESP_LOGI(TAG, "自检[校准 raw=265] ref=%.1f(期望265) det=%d(期望0) applied=%d(期望0) %s",
             (double)s_ref_deg, det, app, ok ? "PASS" : "FAIL");

    struct {
        float raw;
        int expect_rel;
        int expect_det;
        int expect_applied;
        const char *name;
    } cases[] = {
        {265.0f, 0,   0,   0,   "正常摆放 raw=265 → rel 0"},
        {85.0f,  180, 180, 180, "倒置     raw=85  → rel 180"},
        {175.0f, 270, 270, 180, "竖屏     raw=175 → rel 270（不应用）"},
        {355.0f, 90,  90,  180, "竖屏     raw=355 → rel 90（不应用）"},
    };

    for (int i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++) {
        orientation_test_feed_raw(cases[i].raw, 12);  /* 1200ms：滤波收敛 + 500ms 防抖 */
        det = orientation_get_detected();
        app = orientation_get_angle();
        float rel = orientation_rel_angle(orientation_raw_angle(s_fax, s_fay));
        int rel_err = (int)fabsf(rel - (float)cases[i].expect_rel);
        if (rel_err > 180) rel_err = 360 - rel_err;
        ok = (det == cases[i].expect_det) && (app == cases[i].expect_applied) &&
             (rel_err <= 5);
        if (!ok) fails++;
        ESP_LOGI(TAG, "自检[%s] rel=%.0f(期望%d) det=%d(期望%d) applied=%d(期望%d) %s",
                 cases[i].name, (double)rel, cases[i].expect_rel, det,
                 cases[i].expect_det, app, cases[i].expect_applied,
                 ok ? "PASS" : "FAIL");
    }

    /* 平放豁免：|az| 主导时不更新 det/applied */
    for (int i = 0; i < 8; i++) {
        orientation_process(0, 0, -8000);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    det = orientation_get_detected();
    app = orientation_get_angle();
    ok = (det == 90) && (app == 180);   /* det 保持上一档，applied 不变 */
    if (!ok) fails++;
    ESP_LOGI(TAG, "自检[平放豁免] det=%d(期望90 保持) applied=%d(期望180) %s",
             det, app, ok ? "PASS" : "FAIL");

    /* 恢复校准前的基准与屏幕方向 */
    s_calibrated = old_cal;
    s_ref_deg = old_ref;
    orientation_ref_persist(old_cal, old_ref);
    s_applied = 0;
    s_cand = -1;
    s_cand_ms = 0;
    s_filter_init = false;      /* 让真实 IMU 数据重新建立滤波 */
    s_test_mode = false;
    intent_post(INTENT_ROTATE, 0);

    ESP_LOGI(TAG, "自检结束：%d 项失败（%s）", fails, fails ? "见上" : "全部通过");
    vTaskDelete(NULL);
}

void orientation_selftest_start(void)
{
    xTaskCreatePinnedToCore(orientation_selftest_task, "ori_test", 4096, NULL, 2,
                            NULL, 0);
}
#endif
