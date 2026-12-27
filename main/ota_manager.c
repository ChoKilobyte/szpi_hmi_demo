#include "ota_manager.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "asset_store.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_chip_info.h"
#include "esp_crt_bundle.h"
#include "esp_efuse.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sodium.h"
#include "ui_fonts.h"
#include "ui_bitmap_font.h"
#include "ui_pet_frames.h"
#include "s3_hd_render.h"
#include "ui_intent.h"
#include "wifi_net.h"

#define OTA_ERR_CANCELED ESP_ERR_INVALID_STATE
static const char *TAG = "ota_mgr";

#define NVS_NS          "ota_state"
#define NVS_SEC_NS      "ota_sec"
#define MANIFEST_MAX    (16 * 1024)
#define BUNDLE_MJSON_MAX 8192
#define SIG_URL_SUFFIX  ".sig"

#define FW_TIMEOUT_MS       30000
#define FW_TOTAL_TIMEOUT_US (20LL * 60 * 1000000)
#define ASSET_TOTAL_TIMEOUT_US (10LL * 60 * 1000000)

#define CMD_CHECK   1
#define CMD_UPDATE  2

typedef struct {
    uint32_t release_seq;
    char version[32];
    uint32_t security_version;
    size_t size_bytes;
    char sha256[65];
    char notes[144];
    char urls[3][256];
    int url_count;
    bool has_assets;
    uint32_t asset_seq;
    uint32_t asset_size;
    char asset_sha256[65];
    char asset_urls[3][256];
    int asset_url_count;
} manifest_cand_t;

static SemaphoreHandle_t s_lock;
static QueueHandle_t s_cmd_q;
static ota_status_t s_status;
static manifest_cand_t s_cand;
static bool s_has_cand;
static volatile bool s_cancel;
static int64_t s_last_manual_check_us;

/* OTA 大缓冲统一放 PSRAM：固件流式下载 4KB、资源包 4KB、manifest/签名
 * 与同 seq 镜像哈希 4KB，避免下载准备阶段再向内部 RAM 要 16KB+ 连续块。
 * PSRAM 分配失败时回退内部 RAM，仍能按原有路径工作。 */
static void *ota_psram_alloc(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return p;
}

static void lock(void) { if (s_lock) xSemaphoreTake(s_lock, pdMS_TO_TICKS(2000)); }
static void unlock(void) { if (s_lock) xSemaphoreGive(s_lock); }

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (!cap) return;
    size_t n = src ? strlen(src) : 0;
    if (n >= cap) n = cap - 1;
    if (n) memcpy(dst, src, n);
    dst[n] = '\0';
}

static void set_state(ota_state_t st, const char *err)
{
    lock();
    s_status.state = st;
    if (err) copy_str(s_status.last_error, sizeof(s_status.last_error), err);
    else if (st != OTA_ST_FAILED && st != OTA_ST_CHECK_FAILED) s_status.last_error[0] = '\0';
    unlock();
}

static void set_error_saved(ota_state_t st, const char *err)
{
    set_state(st, err);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "last_err", err ? err : "");
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGE(TAG, "%s: %s", st == OTA_ST_CHECK_FAILED ? "check failed" : "OTA failed", err ? err : "");
}

static uint32_t get_cur_seq(void)
{
    nvs_handle_t h;
    uint32_t v = CONFIG_HMI_OTA_CURRENT_SEQ;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, "cur_seq", &v);
        nvs_close(h);
    }
    return v;
}

static void set_cur_seq(uint32_t v)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u32(h, "cur_seq", v);
        nvs_commit(h);
        nvs_close(h);
    }
}

static uint32_t get_u32_key(const char *key)
{
    nvs_handle_t h;
    uint32_t v = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, key, &v);
        nvs_close(h);
    }
    return v;
}

static void set_u32_key(const char *key, uint32_t v)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u32(h, key, v);
        nvs_commit(h);
        nvs_close(h);
    }
}

static bool get_pubkey_bytes(uint8_t out[32])
{
    char hex[96] = {0};
    nvs_handle_t h;
    size_t len = sizeof(hex);
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_str(h, "pubkey", hex, &len);
        nvs_close(h);
    }
    if (strlen(hex) != 64) copy_str(hex, sizeof(hex), CONFIG_HMI_OTA_MANIFEST_PUBKEY);
    if (strlen(hex) != 64) return false;
    for (int i = 0; i < 32; i++) {
        char b[3] = {hex[i * 2], hex[i * 2 + 1], 0};
        char *end = NULL;
        long v = strtol(b, &end, 16);
        if (!end || *end != 0) return false;
        out[i] = (uint8_t)v;
    }
    return true;
}

static void get_token(char *out, size_t cap)
{
    out[0] = '\0';
    nvs_handle_t h;
    size_t len = cap;
    if (nvs_open(NVS_SEC_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_str(h, "token", out, &len);
        nvs_close(h);
    }
    if (!out[0] && CONFIG_HMI_OTA_VPS_TOKEN[0]) copy_str(out, cap, CONFIG_HMI_OTA_VPS_TOKEN);
}

static void get_lan_base(char *out, size_t cap)
{
    if (CONFIG_HMI_OTA_LAN_BASE_URL[0]) copy_str(out, cap, CONFIG_HMI_OTA_LAN_BASE_URL);
    else if (CONFIG_HMI_CHOBIST_HOST[0]) {
        snprintf(out, cap, "http://%s:%d", CONFIG_HMI_CHOBIST_HOST, CONFIG_HMI_HTTP_PORT);
    } else copy_str(out, cap, "http://192.168.0.7:5000");
    size_t n = strlen(out);
    while (n > 0 && out[n - 1] == '/') out[--n] = '\0';
}

static void get_vps_base(char *out, size_t cap)
{
    out[0] = '\0';
    nvs_handle_t h;
    size_t len = cap;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_str(h, "vps_url", out, &len);
        nvs_close(h);
    }
    if (!out[0] && CONFIG_HMI_OTA_VPS_BASE_URL[0]) copy_str(out, cap, CONFIG_HMI_OTA_VPS_BASE_URL);
    size_t n = strlen(out);
    while (n > 0 && out[n - 1] == '/') out[--n] = '\0';
}

static bool url_wants_token(const char *url, const char *vps_base)
{
    if (vps_base && vps_base[0] && strncmp(url, vps_base, strlen(vps_base)) == 0) return true;
    return strncmp(url, "https://", 8) == 0;
}

static esp_err_t http_open_get(const char *url, bool want_token, int timeout_ms,
                              esp_http_client_handle_t *out_client, int64_t *content_len,
                              int *http_status)
{
    *out_client = NULL;
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = timeout_ms,
        .disable_auto_redirect = true,
        .buffer_size = 4096,
    };
    if (strncmp(url, "https://", 8) == 0) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ESP_ERR_NO_MEM;

    char token[192] = {0};
    if (want_token) {
        get_token(token, sizeof(token));
        if (token[0]) {
            char auth[224];
            snprintf(auth, sizeof(auth), "Bearer %s", token);
            esp_http_client_set_header(client, "Authorization", auth);
            memset(auth, 0, sizeof(auth));
        }
        memset(token, 0, sizeof(token));
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        return err;
    }
    int64_t cl = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGW(TAG, "HTTP %d for download (redirect auto-follow disabled)", status);
        esp_http_client_cleanup(client);
        if (http_status) *http_status = status;
        return (status == 401 || status == 403) ? ESP_ERR_HTTP_FETCH_HEADER : ESP_FAIL;
    }
    *out_client = client;
    if (content_len) *content_len = cl;
    if (http_status) *http_status = status;
    return ESP_OK;
}

/* 读取整段小文件到内存（manifest / .sig）；token 仅在 want_token 时附加。 */
static esp_err_t http_get_small(const char *url, bool want_token, size_t max_bytes,
                                uint8_t **out_buf, size_t *out_len)
{
    esp_http_client_handle_t client = NULL;
    int64_t cl = 0;
    int status = 0;
    esp_err_t err = http_open_get(url, want_token, 15000, &client, &cl, &status);
    if (err != ESP_OK) return err;
    if (cl > (int64_t)max_bytes) {
        esp_http_client_cleanup(client);
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t *buf = ota_psram_alloc(max_bytes + 1);
    if (!buf) {
        esp_http_client_cleanup(client);
        return ESP_ERR_NO_MEM;
    }
    size_t total = 0;
    while (total < max_bytes) {
        int r = esp_http_client_read(client, (char *)buf + total, (int)(max_bytes - total));
        if (r > 0) { total += (size_t)r; continue; }
        if (r == 0) break;
        heap_caps_free(buf);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }
    char extra = 0;
    if (total == max_bytes && esp_http_client_read(client, &extra, 1) > 0) {
        heap_caps_free(buf);
        esp_http_client_cleanup(client);
        return ESP_ERR_INVALID_SIZE;
    }
    esp_http_client_cleanup(client);
    buf[total] = 0;
    *out_buf = buf;
    *out_len = total;
    return ESP_OK;
}

static bool decode_sig(const uint8_t *in, size_t n, uint8_t sig[64])
{
    if (n == 64) { memcpy(sig, in, 64); return true; }
    if (n == 128) {
        for (int i = 0; i < 64; i++) {
            char b[3] = {(char)in[i * 2], (char)in[i * 2 + 1], 0};
            char *end = NULL;
            long v = strtol(b, &end, 16);
            if (!end || *end != 0) return false;
            sig[i] = (uint8_t)v;
        }
        return true;
    }
    size_t binlen = 0;
    if (sodium_base642bin(sig, 64, (const char *)in, n, NULL, &binlen, NULL, sodium_base64_VARIANT_ORIGINAL) == 0 && binlen == 64) {
        return true;
    }
    return false;
}

static void digest_hex(const uint8_t d[32], char out[65])
{
    static const char H[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2] = H[d[i] >> 4];
        out[i * 2 + 1] = H[d[i] & 0x0F];
    }
    out[64] = '\0';
}

static bool parse_urls(cJSON *arr, char urls[3][256], int *count)
{
    *count = 0;
    if (!cJSON_IsArray(arr)) return true;
    cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        if (*count >= 3) break;
        if (cJSON_IsString(it) && strlen(it->valuestring) < 255) {
            copy_str(urls[*count], 256, it->valuestring);
            (*count)++;
        }
    }
    return *count > 0;
}

static esp_err_t parse_manifest(const uint8_t *raw, size_t len, manifest_cand_t *out, char *errbuf, size_t errcap)
{
    cJSON *root = cJSON_ParseWithLength((const char *)raw, len);
    if (!root) { copy_str(errbuf, errcap, "manifest JSON 解析失败"); return ESP_ERR_INVALID_RESPONSE; }

    esp_err_t ret = ESP_OK;
    cJSON *schema = cJSON_GetObjectItemCaseSensitive(root, "schema_version");
    cJSON *product = cJSON_GetObjectItemCaseSensitive(root, "product");
    cJSON *hw = cJSON_GetObjectItemCaseSensitive(root, "hardware_rev");
    cJSON *layout = cJSON_GetObjectItemCaseSensitive(root, "partition_layout");
    cJSON *seq = cJSON_GetObjectItemCaseSensitive(root, "release_seq");
    cJSON *ver = cJSON_GetObjectItemCaseSensitive(root, "version");
    cJSON *sec = cJSON_GetObjectItemCaseSensitive(root, "security_version");
    cJSON *size = cJSON_GetObjectItemCaseSensitive(root, "size_bytes");
    cJSON *sha = cJSON_GetObjectItemCaseSensitive(root, "sha256");
    cJSON *urls = cJSON_GetObjectItemCaseSensitive(root, "urls");
    cJSON *notes = cJSON_GetObjectItemCaseSensitive(root, "notes");

    memset(out, 0, sizeof(*out));
    if (!cJSON_IsNumber(schema) || schema->valueint != 1 ||
        !cJSON_IsString(product) || strcmp(product->valuestring, "xiaoan-esp32s3") != 0 ||
        !cJSON_IsString(hw) || strcmp(hw->valuestring, "szpi-s3-n16r8") != 0 ||
        !cJSON_IsString(layout) || strcmp(layout->valuestring, "ota6m-assets-v1") != 0) {
        copy_str(errbuf, errcap, "product/hardware/布局不兼容，拒绝升级");
        ret = ESP_ERR_NOT_SUPPORTED; goto done;
    }
    if (!cJSON_IsNumber(seq) || seq->valuedouble <= 0 || seq->valuedouble > 0xFFFFFFFFULL ||
        !cJSON_IsNumber(size) || size->valuedouble < 1024 || !cJSON_IsString(sha) ||
        strlen(sha->valuestring) != 64 || !cJSON_IsNumber(sec)) {
        copy_str(errbuf, errcap, "manifest 字段缺失或非法");
        ret = ESP_ERR_INVALID_RESPONSE; goto done;
    }
    out->release_seq = (uint32_t)seq->valuedouble;
    out->size_bytes = (size_t)size->valuedouble;
    out->security_version = (uint32_t)sec->valuedouble;
    copy_str(out->sha256, sizeof(out->sha256), sha->valuestring);
    if (cJSON_IsString(ver)) copy_str(out->version, sizeof(out->version), ver->valuestring);
    if (cJSON_IsString(notes)) copy_str(out->notes, sizeof(out->notes), notes->valuestring);

    if (!parse_urls(urls, out->urls, &out->url_count)) {
        copy_str(errbuf, errcap, "manifest 缺少固件下载 URL");
        ret = ESP_ERR_INVALID_RESPONSE; goto done;
    }

    uint32_t efuse_sec = esp_efuse_read_secure_version();
    const esp_app_desc_t *cur = esp_app_get_description();
    if (!esp_efuse_check_secure_version(out->security_version) ||
        (cur && out->security_version < cur->secure_version)) {
        copy_str(errbuf, errcap, "security_version 低于芯片/当前安全版本");
        ret = ESP_ERR_NOT_SUPPORTED; goto done;
    }

    const esp_partition_t *next_p = esp_ota_get_next_update_partition(NULL);
    if (!next_p || out->size_bytes > next_p->size) {
        copy_str(errbuf, errcap, "固件大小超过 OTA 槽容量");
        ret = ESP_ERR_INVALID_SIZE; goto done;
    }

    cJSON *assets = cJSON_GetObjectItemCaseSensitive(root, "assets");
    if (cJSON_IsObject(assets)) {
        cJSON *aabi = cJSON_GetObjectItemCaseSensitive(assets, "abi");
        cJSON *aseq = cJSON_GetObjectItemCaseSensitive(assets, "release_seq");
        cJSON *asz = cJSON_GetObjectItemCaseSensitive(assets, "size_bytes");
        cJSON *asha = cJSON_GetObjectItemCaseSensitive(assets, "sha256");
        cJSON *aurls = cJSON_GetObjectItemCaseSensitive(assets, "urls");
        if (!cJSON_IsNumber(aabi) || aabi->valueint != ASSET_ABI_VERSION) {
            copy_str(errbuf, errcap, "资源包 asset ABI 不兼容，下载前拒绝");
            ret = ESP_ERR_NOT_SUPPORTED; goto done;
        }
        if (!cJSON_IsNumber(asz) || asz->valuedouble < 16 ||
            !cJSON_IsString(asha) || strlen(asha->valuestring) != 64 ||
            !parse_urls(aurls, out->asset_urls, &out->asset_url_count)) {
            copy_str(errbuf, errcap, "manifest assets 字段非法");
            ret = ESP_ERR_INVALID_RESPONSE; goto done;
        }
        out->has_assets = true;
        out->asset_seq = cJSON_IsNumber(aseq) ? (uint32_t)aseq->valuedouble : 0;
        out->asset_size = (uint32_t)asz->valuedouble;
        copy_str(out->asset_sha256, sizeof(out->asset_sha256), asha->valuestring);
    }

done:
    cJSON_Delete(root);
    (void)efuse_sec;
    return ret;
}

/* 对运行槽前 size_bytes 字节计算 SHA-256（与最终 .bin 文件同口径）。 */
static esp_err_t running_prefix_sha256(const esp_partition_t *running, size_t size_bytes, char out_hex[65])
{
    uint8_t *buf = ota_psram_alloc(4096);
    if (!buf) return ESP_ERR_NO_MEM;
    crypto_hash_sha256_state st;
    crypto_hash_sha256_init(&st);
    size_t off = 0;
    while (off < size_bytes) {
        size_t want = size_bytes - off > 4096 ? 4096 : size_bytes - off;
        if (esp_partition_read(running, off, buf, want) != ESP_OK) {
            heap_caps_free(buf);
            return ESP_FAIL;
        }
        crypto_hash_sha256_update(&st, buf, want);
        off += want;
    }
    heap_caps_free(buf);
    uint8_t d[32];
    crypto_hash_sha256_final(&st, d);
    digest_hex(d, out_hex);
    return ESP_OK;
}

static esp_err_t fetch_signed_manifest(const char *base, bool is_vps, manifest_cand_t *out,
                                      char *errbuf, size_t errcap)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char dev[24];
    snprintf(dev, sizeof(dev), "xiaoan-%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    char murl[512], surl[512];
    snprintf(murl, sizeof(murl), "%s/api/ota/v1/devices/%s/manifest?channel=%s",
             base, dev, CONFIG_HMI_OTA_CHANNEL);
    snprintf(surl, sizeof(surl), "%s/api/ota/v1/devices/%s/manifest%s?channel=%s",
             base, dev, SIG_URL_SUFFIX, CONFIG_HMI_OTA_CHANNEL);

    bool want_token = url_wants_token(murl, is_vps ? base : NULL);
    uint8_t *mraw = NULL, *sraw = NULL;
    size_t mlen = 0, slen = 0;
    esp_err_t err = http_get_small(murl, want_token, MANIFEST_MAX, &mraw, &mlen);
    if (err != ESP_OK) {
        snprintf(errbuf, errcap, "%s manifest 请求失败 (%s)", is_vps ? "VPS" : "LAN", esp_err_to_name(err));
        goto fail;
    }
    err = http_get_small(surl, want_token, 1024, &sraw, &slen);
    if (err != ESP_OK) {
        snprintf(errbuf, errcap, "%s manifest.sig 请求失败 (%s)", is_vps ? "VPS" : "LAN", esp_err_to_name(err));
        goto fail;
    }
    uint8_t sig[64], pk[32];
    if (!decode_sig(sraw, slen, sig)) {
        copy_str(errbuf, errcap, "manifest 签名格式错误");
        err = ESP_ERR_INVALID_RESPONSE;
        goto fail;
    }
    if (!get_pubkey_bytes(pk)) {
        copy_str(errbuf, errcap, "未配置有效 manifest 公钥");
        err = ESP_ERR_INVALID_STATE;
        goto fail;
    }
    if (sodium_init() < 0) ESP_LOGW(TAG, "sodium_init failed");
    if (crypto_sign_verify_detached(sig, mraw, mlen, pk) != 0) {
        copy_str(errbuf, errcap, "manifest Ed25519 验签失败");
        err = ESP_ERR_INVALID_CRC;
        goto fail;
    }
    err = parse_manifest(mraw, mlen, out, errbuf, errcap);
    if (err != ESP_OK) goto fail;

    /* 若 urls 为空已在 parse_manifest 拒绝；这里补齐空 asset_urls 的默认端点。 */
    heap_caps_free(mraw);
    heap_caps_free(sraw);
    ESP_LOGI(TAG, "manifest verified via %s: seq=%u version=%s size=%u",
             is_vps ? "VPS" : "LAN", out->release_seq, out->version, (unsigned)out->size_bytes);
    return ESP_OK;

fail:
    if (mraw) heap_caps_free(mraw);
    if (sraw) heap_caps_free(sraw);
    return err;
}

static esp_err_t do_check_manifest(bool auto_boot)
{
    char lan_base[160], vps_base[160];
    get_lan_base(lan_base, sizeof(lan_base));
    get_vps_base(vps_base, sizeof(vps_base));

    struct { char base[160]; bool is_vps; } eps[2];
    int ep_count = 0;
    eps[ep_count].is_vps = false;
    copy_str(eps[ep_count++].base, sizeof(eps[0].base), lan_base);
    if (vps_base[0] &&
        (strncmp(vps_base, "https://", 8) != 0 || wifi_net_time_synced())) {
        eps[ep_count].is_vps = true;
        copy_str(eps[ep_count++].base, sizeof(eps[0].base), vps_base);
    }

    manifest_cand_t cand;
    char errbuf[112] = "无可用 OTA 端点";
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < ep_count; i++) {
        err = fetch_signed_manifest(eps[i].base, eps[i].is_vps, &cand, errbuf, sizeof(errbuf));
        if (err == ESP_OK) break;
        ESP_LOGW(TAG, "endpoint %d manifest check failed: %s", i, errbuf);
    }
    if (err != ESP_OK) {
        s_has_cand = false;
        set_error_saved(OTA_ST_CHECK_FAILED, errbuf);
        return err;
    }

    uint32_t cur_seq = get_cur_seq();
    lock();
    s_status.current_seq = cur_seq;
    s_status.target_seq = cand.release_seq;
    s_status.target_version[0] = '\0';
    copy_str(s_status.target_version, sizeof(s_status.target_version), cand.version);
    copy_str(s_status.notes, sizeof(s_status.notes), cand.notes);
    s_status.last_error[0] = '\0';
    unlock();

    if (cand.release_seq < cur_seq) {
        s_has_cand = false;
        set_state(OTA_ST_NO_UPDATE, NULL);
        ESP_LOGI(TAG, "release_seq %u < current %u, reject downgrade", cand.release_seq, cur_seq);
        return ESP_OK;
    }
    if (cand.release_seq == cur_seq) {
        const esp_partition_t *run = esp_ota_get_running_partition();
        char run_sha[65] = {0};
        if (run && cand.size_bytes <= run->size &&
            running_prefix_sha256(run, cand.size_bytes, run_sha) == ESP_OK &&
            strcasecmp(run_sha, cand.sha256) == 0) {
            s_has_cand = false;
            set_state(OTA_ST_NO_UPDATE, NULL);
            ESP_LOGI(TAG, "same release_seq and sha256 -> no update");
            return ESP_OK;
        }
        s_has_cand = false;
        set_error_saved(OTA_ST_CHECK_FAILED, "相同 release_seq 但固件哈希不同（发布异常）");
        return ESP_ERR_INVALID_STATE;
    }

    memcpy(&s_cand, &cand, sizeof(cand));
    s_has_cand = true;
    set_state(OTA_ST_UPDATE_AVAILABLE, NULL);
    ESP_LOGI(TAG, "update available: %s seq %u -> %u (%s)", cand.version, cur_seq, cand.release_seq, auto_boot ? "boot" : "manual");
    return ESP_OK;
}

/* 业务层流式下载固件到目标 OTA 槽并做外部 SHA-256；不切启动分区。 */
static esp_err_t download_firmware_once(const char *url, const esp_partition_t *target,
                                       const manifest_cand_t *m, bool *fatal, bool *user_cancelled)
{
    *fatal = false;
    *user_cancelled = false;
    bool is_https = strncmp(url, "https://", 8) == 0;
    bool want_token = is_https || (strlen(CONFIG_HMI_OTA_VPS_BASE_URL) > 0 &&
                                   strncmp(url, CONFIG_HMI_OTA_VPS_BASE_URL,
                                           strlen(CONFIG_HMI_OTA_VPS_BASE_URL)) == 0);
    char vps_base[160];
    get_vps_base(vps_base, sizeof(vps_base));
    if (vps_base[0] && strncmp(url, vps_base, strlen(vps_base)) == 0) want_token = true;

    esp_http_client_handle_t client = NULL;
    int64_t cl = 0;
    int status = 0;
    esp_err_t err = http_open_get(url, want_token, FW_TIMEOUT_MS, &client, &cl, &status);
    if (err != ESP_OK) {
        if (status == 401 || status == 403) *fatal = true;
        return err;
    }
    if (cl != (int64_t)m->size_bytes) {
        ESP_LOGE(TAG, "Content-Length %lld != manifest size %u", (long long)cl, (unsigned)m->size_bytes);
        *fatal = true;
        esp_http_client_cleanup(client);
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t *buf = ota_psram_alloc(4096);
    if (!buf) {
        esp_http_client_cleanup(client);
        return ESP_ERR_NO_MEM;
    }

    esp_ota_handle_t oh = 0;
    bool begun = false;
    crypto_hash_sha256_state sha;
    crypto_hash_sha256_init(&sha);
    uint8_t hdr[512];
    size_t hlen = 0;
    int64_t deadline = esp_timer_get_time() + FW_TOTAL_TIMEOUT_US;

    while (hlen < sizeof(hdr)) {
        if (s_cancel) { *user_cancelled = true; err = OTA_ERR_CANCELED; goto fail; }
        int r = esp_http_client_read(client, (char *)hdr + hlen, (int)(sizeof(hdr) - hlen));
        if (r > 0) { hlen += (size_t)r; continue; }
        if (esp_timer_get_time() > deadline) { err = ESP_ERR_TIMEOUT; goto fail; }
        if (r == 0 && !esp_http_client_is_complete_data_received(client)) continue;
        ESP_LOGW(TAG, "short read on image header (%u/512): %d", (unsigned)hlen, r);
        err = ESP_FAIL;
        goto fail;
    }
    esp_image_header_t *ih = (esp_image_header_t *)hdr;
    esp_app_desc_t *ad = (esp_app_desc_t *)(hdr + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t));
    if (ih->magic != 0xE9 || (int)ih->chip_id != (int)CHIP_ESP32S3 ||
        ad->magic_word != ESP_APP_DESC_MAGIC_WORD ||
        !esp_efuse_check_secure_version(ad->secure_version) ||
        m->security_version > ad->secure_version) {
        ESP_LOGE(TAG, "image header/chip/security reject: magic=%02x chip=%d sec=%u",
                 ih->magic, (int)ih->chip_id, (unsigned)ad->secure_version);
        *fatal = true;
        err = ESP_ERR_NOT_SUPPORTED;
        goto fail;
    }
    ESP_LOGI(TAG, "target app header ok: ver=%s secure_ver=%u", ad->version, (unsigned)ad->secure_version);

    err = esp_ota_begin(target, m->size_bytes, &oh);
    if (err != ESP_OK) {
        if (err == ESP_ERR_INVALID_STATE) *fatal = true;
        goto fail;
    }
    begun = true;

    crypto_hash_sha256_update(&sha, hdr, sizeof(hdr));
    if (esp_ota_write(oh, hdr, sizeof(hdr)) != ESP_OK) { err = ESP_FAIL; goto fail; }

    size_t written = sizeof(hdr);
    int last_pct = -1;
    while (written < m->size_bytes) {
        if (s_cancel) { *user_cancelled = true; err = OTA_ERR_CANCELED; goto fail; }
        if (esp_timer_get_time() > deadline) { err = ESP_ERR_TIMEOUT; goto fail; }
        size_t want = m->size_bytes - written;
        if (want > 4096) want = 4096;
        int r = esp_http_client_read(client, (char *)buf, (int)want);
        if (r > 0) {
            crypto_hash_sha256_update(&sha, buf, (size_t)r);
            if (esp_ota_write(oh, buf, (size_t)r) != ESP_OK) { err = ESP_FAIL; goto fail; }
            written += (size_t)r;
            int pct = (int)(written * 100ULL / m->size_bytes);
            if (pct != last_pct && (pct % 5 == 0 || pct == 100)) {
                lock();
                s_status.progress_pct = (uint32_t)pct;
                unlock();
            }
        } else if (r == 0) {
            if (esp_http_client_is_complete_data_received(client)) break;
            vTaskDelay(pdMS_TO_TICKS(20));
        } else {
            err = ESP_FAIL;
            goto fail;
        }
    }

    char extra = 0;
    if (written == m->size_bytes && esp_http_client_read(client, &extra, 1) > 0) {
        *fatal = true;
        err = ESP_ERR_INVALID_SIZE;
        goto fail;
    }
    if (written != m->size_bytes) {
        err = ESP_ERR_INVALID_SIZE;
        goto fail;
    }

    lock();
    s_status.state = OTA_ST_VERIFYING;
    unlock();
    err = esp_ota_end(oh);
    begun = false;   /* esp_ota_end 无论成败都会释放句柄 */
    if (err != ESP_OK) {
        *fatal = true;
        goto fail;
    }

    uint8_t d[32];
    char hex[65];
    crypto_hash_sha256_final(&sha, d);
    digest_hex(d, hex);
    if (strcasecmp(hex, m->sha256) != 0) {
        ESP_LOGE(TAG, "external SHA-256 mismatch: got %s expect %s", hex, m->sha256);
        *fatal = true;
        err = ESP_ERR_INVALID_CRC;
        goto fail;
    }

    heap_caps_free(buf);
    esp_http_client_cleanup(client);
    ESP_LOGI(TAG, "firmware downloaded and SHA-256 verified (%u B), target %s",
             (unsigned)written, target->label);
    return ESP_OK;

fail:
    heap_caps_free(buf);
    if (begun) esp_ota_abort(oh);
    if (client) esp_http_client_cleanup(client);
    return err;
}

/*---------------- 资源 bundle（XAB1）流式写入备用 bank ----------------
 * 布局：'XAB1' + u32 manifest_size + manifest_json + 按 manifest.files 顺序的
 * (u32 data_size + data) 记录；外层 SHA-256 覆盖整个 bundle 字节流。 */

typedef struct {
    esp_http_client_handle_t client;
    crypto_hash_sha256_state outer;
    size_t total;
} bundle_reader_t;

static bool br_read(bundle_reader_t *br, uint8_t *dst, size_t n)
{
    size_t off = 0;
    while (off < n) {
        if (s_cancel) return false;
        int r = esp_http_client_read(br->client, (char *)dst + off, (int)(n - off));
        if (r <= 0) return false;
        crypto_hash_sha256_update(&br->outer, dst + off, (size_t)r);
        br->total += (size_t)r;
        off += (size_t)r;
    }
    return true;
}

static bool safe_rel_path(const char *p)
{
    if (!p || !p[0] || p[0] == '/' || strlen(p) >= 64) return false;
    if (strstr(p, "..") || strchr(p, '\\')) return false;
    return true;
}

static bool read_asset_seq_from_manifest(char bank, uint32_t *seq_out)
{
    char mp[64];
    asset_store_manifest_path(bank, mp, sizeof(mp));
    FILE *f = fopen(mp, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > BUNDLE_MJSON_MAX) { fclose(f); return false; }
    char *j = ota_psram_alloc((size_t)sz + 1);
    if (!j) { fclose(f); return false; }
    size_t rd = fread(j, 1, (size_t)sz, f);
    fclose(f);
    j[rd] = 0;
    bool ok = false;
    cJSON *root = cJSON_Parse(j);
    if (root) {
        cJSON *s = cJSON_GetObjectItemCaseSensitive(root, "release_seq");
        if (cJSON_IsNumber(s)) { *seq_out = (uint32_t)s->valuedouble; ok = true; }
        cJSON_Delete(root);
    }
    heap_caps_free(j);
    return ok;
}

static void unlink_manifest_files(char bank, cJSON *root)
{
    char bdir[32];
    asset_store_bank_dir(bank, bdir, sizeof(bdir));
    cJSON *files = cJSON_GetObjectItemCaseSensitive(root, "files");
    cJSON *it;
    cJSON_ArrayForEach(it, files) {
        cJSON *jp = cJSON_GetObjectItemCaseSensitive(it, "path");
        if (cJSON_IsString(jp) && safe_rel_path(jp->valuestring)) {
            char p[128];
            snprintf(p, sizeof(p), "%s/%s", bdir, jp->valuestring);
            unlink(p);
        }
    }
}

static esp_err_t stage_bundle_once(const char *url, char bank, const manifest_cand_t *m,
                                  bool *fatal, bool *cancelled)
{
    *fatal = false;
    *cancelled = false;
    char vps_base[160];
    get_vps_base(vps_base, sizeof(vps_base));
    bool want_token = strncmp(url, "https://", 8) == 0 ||
                      (vps_base[0] && strncmp(url, vps_base, strlen(vps_base)) == 0);

    esp_http_client_handle_t client = NULL;
    int64_t cl = 0;
    int status = 0;
    char *mjson = NULL;
    esp_err_t ret = ESP_FAIL;
    esp_err_t err = http_open_get(url, want_token, 30000, &client, &cl, &status);
    if (err != ESP_OK) {
        if (status == 401 || status == 403) *fatal = true;
        return err;
    }
    if (cl != (int64_t)m->asset_size) {
        *fatal = true;
        esp_http_client_cleanup(client);
        return ESP_ERR_INVALID_SIZE;
    }

    bundle_reader_t br = { .client = client, .total = 0 };
    crypto_hash_sha256_init(&br.outer);

    uint8_t hdr8[8];
    if (!br_read(&br, hdr8, 8) || memcmp(hdr8, "XAB1", 4) != 0) {
        err = ESP_ERR_INVALID_RESPONSE;
        goto fail;
    }
    uint32_t msz = (uint32_t)hdr8[4] | ((uint32_t)hdr8[5] << 8) |
                   ((uint32_t)hdr8[6] << 16) | ((uint32_t)hdr8[7] << 24);
    if (msz < 16 || msz > BUNDLE_MJSON_MAX) {
        *fatal = true;
        err = ESP_ERR_INVALID_SIZE;
        goto fail;
    }
    mjson = ota_psram_alloc((size_t)msz + 1);
    if (!mjson) { err = ESP_ERR_NO_MEM; goto fail; }
    if (!br_read(&br, (uint8_t *)mjson, msz)) {
        err = ESP_FAIL;
        goto fail;
    }
    mjson[msz] = 0;

    cJSON *root = cJSON_Parse(mjson);
    if (!root) { err = ESP_ERR_INVALID_RESPONSE; goto fail; }
    cJSON *abi = cJSON_GetObjectItemCaseSensitive(root, "asset_abi");
    cJSON *files = cJSON_GetObjectItemCaseSensitive(root, "files");
    int fcount = cJSON_IsArray(files) ? cJSON_GetArraySize(files) : 0;
    if (!cJSON_IsNumber(abi) || abi->valueint != ASSET_ABI_VERSION || fcount < 1 || fcount > 64) {
        cJSON_Delete(root);
        heap_caps_free(mjson);
        mjson = NULL;
        *fatal = true;
        err = ESP_ERR_NOT_SUPPORTED;
        goto fail;
    }

    char bdir[32];
    asset_store_bank_dir(bank, bdir, sizeof(bdir));
    char subdir[64];
    snprintf(subdir, sizeof(subdir), "%s/pet", bdir);
    mkdir(bdir, 0755);
    mkdir(subdir, 0755);

    uint8_t *buf = ota_psram_alloc(4096);
    if (!buf) { cJSON_Delete(root); heap_caps_free(mjson); mjson = NULL; err = ESP_ERR_NO_MEM; goto fail; }

    ret = ESP_OK;
    cJSON *it;
    cJSON_ArrayForEach(it, files) {
        if (s_cancel) { *cancelled = true; ret = OTA_ERR_CANCELED; break; }
        cJSON *jp = cJSON_GetObjectItemCaseSensitive(it, "path");
        cJSON *jsz = cJSON_GetObjectItemCaseSensitive(it, "size");
        cJSON *jsh = cJSON_GetObjectItemCaseSensitive(it, "sha256");
        if (!cJSON_IsString(jp) || !safe_rel_path(jp->valuestring) ||
            !cJSON_IsNumber(jsz) || jsz->valuedouble < 1 ||
            !cJSON_IsString(jsh) || strlen(jsh->valuestring) != 64) {
            *fatal = true; ret = ESP_ERR_INVALID_RESPONSE; break;
        }
        uint32_t expected = (uint32_t)jsz->valuedouble;
        uint8_t szb[4];
        if (!br_read(&br, szb, 4)) { ret = ESP_FAIL; break; }
        uint32_t dsz = (uint32_t)szb[0] | ((uint32_t)szb[1] << 8) |
                       ((uint32_t)szb[2] << 16) | ((uint32_t)szb[3] << 24);
        if (dsz != expected || dsz > 8 * 1024 * 1024) {
            *fatal = true; ret = ESP_ERR_INVALID_SIZE; break;
        }

        char fpath[128];
        snprintf(fpath, sizeof(fpath), "%s/%s", bdir, jp->valuestring);
        FILE *f = fopen(fpath, "wb");
        if (!f) { ret = ESP_FAIL; break; }
        crypto_hash_sha256_state fsha;
        crypto_hash_sha256_init(&fsha);
        uint32_t left = dsz;
        bool ok = true;
        while (left > 0) {
            if (s_cancel) { ok = false; *cancelled = true; break; }
            size_t want = left > 4096 ? 4096 : left;
            int r = esp_http_client_read(client, (char *)buf, (int)want);
            if (r > 0) {
                crypto_hash_sha256_update(&br.outer, buf, (size_t)r);
                crypto_hash_sha256_update(&fsha, buf, (size_t)r);
                br.total += (size_t)r;
                if (fwrite(buf, 1, (size_t)r, f) != (size_t)r) { ok = false; break; }
                left -= (uint32_t)r;
                lock();
                s_status.progress_pct = (uint32_t)(100ULL * br.total / m->asset_size);
                if (s_status.progress_pct > 100) s_status.progress_pct = 100;
                unlock();
            } else {
                ok = false;
                break;
            }
        }
        bool werr = ferror(f) != 0;
        fclose(f);
        if (!ok || werr) {
            ret = *cancelled ? OTA_ERR_CANCELED : ESP_FAIL;
            break;
        }
        uint8_t fd[32];
        char fhex[65];
        crypto_hash_sha256_final(&fsha, fd);
        digest_hex(fd, fhex);
        if (strcasecmp(fhex, jsh->valuestring) != 0) {
            ESP_LOGE(TAG, "bundle file sha mismatch %s", fpath);
            *fatal = true;
            ret = ESP_ERR_INVALID_CRC;
            break;
        }
    }
    heap_caps_free(buf);
    if (ret != ESP_OK) {
        unlink_manifest_files(bank, root);
        cJSON_Delete(root);
        heap_caps_free(mjson);
        mjson = NULL;
        goto fail;
    }

    char extra = 0;
    if (esp_http_client_read(client, &extra, 1) > 0 || br.total != m->asset_size) {
        unlink_manifest_files(bank, root);
        cJSON_Delete(root);
        heap_caps_free(mjson);
        mjson = NULL;
        *fatal = true;
        ret = ESP_ERR_INVALID_SIZE;
        goto fail;
    }
    uint8_t od[32];
    char ohex[65];
    crypto_hash_sha256_final(&br.outer, od);
    digest_hex(od, ohex);
    if (strcasecmp(ohex, m->asset_sha256) != 0) {
        unlink_manifest_files(bank, root);
        cJSON_Delete(root);
        heap_caps_free(mjson);
        mjson = NULL;
        *fatal = true;
        ret = ESP_ERR_INVALID_CRC;
        goto fail;
    }

    /* 全部文件与外层哈希通过后再原子替换 manifest（保留原始 JSON 字节）。 */
    char mtmp[80], mfinal[64];
    asset_store_manifest_path(bank, mfinal, sizeof(mfinal));
    snprintf(mtmp, sizeof(mtmp), "%s.tmp", mfinal);
    FILE *mf = fopen(mtmp, "wb");
    bool mw_ok = mf && fwrite(mjson, 1, msz, mf) == msz;
    if (mf) fclose(mf);
    heap_caps_free(mjson);
    mjson = NULL;
    cJSON_Delete(root);
    if (!mw_ok || rename(mtmp, mfinal) != 0) { ret = ESP_FAIL; goto fail; }

    esp_http_client_cleanup(client);
    if (asset_store_verify_bank(bank, false) != ESP_OK) return ESP_FAIL;
    ESP_LOGI(TAG, "asset bundle verified & committed to bank_%c (%u B)", bank, (unsigned)br.total);
    return ESP_OK;

fail:
    if (mjson) heap_caps_free(mjson);
    esp_http_client_cleanup(client);
    asset_store_remove_bank_files(bank);
    return ret;
}

static esp_err_t do_stage_assets(const manifest_cand_t *m, char *out_bank)
{
    char active = asset_store_active_bank_char();
    uint32_t active_seq = 0;
    if (read_asset_seq_from_manifest(active, &active_seq) &&
        m->asset_seq != 0 && active_seq == m->asset_seq &&
        asset_store_verify_bank(active, false) == ESP_OK) {
        int target_slot = esp_ota_get_running_partition()->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1 ? 0 : 1;
        esp_err_t err = asset_store_set_slot_bank(target_slot, active);
        if (err == ESP_OK) {
            *out_bank = active;
            ESP_LOGI(TAG, "asset release_seq %u already active in bank_%c, reuse", m->asset_seq, active);
            return ESP_OK;
        }
    }

    char bank = asset_store_staging_bank_char();
    asset_store_remove_bank_files(bank);
    char mp[64], tmp[72];
    asset_store_manifest_path(bank, mp, sizeof(mp));
    snprintf(tmp, sizeof(tmp), "%s.tmp", mp);
    unlink(tmp);

    lock();
    s_status.state = OTA_ST_STAGING_ASSETS;
    s_status.progress_pct = 0;
    unlock();

    for (int i = 0; i < m->asset_url_count; i++) {
        const char *url = m->asset_urls[i];
        if (strncmp(url, "https://", 8) == 0 && !wifi_net_time_synced()) continue;
        bool fatal = false, cancelled = false;
        esp_err_t err = stage_bundle_once(url, bank, m, &fatal, &cancelled);
        if (err == ESP_OK) {
            int target_slot = esp_ota_get_running_partition()->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1 ? 0 : 1;
            err = asset_store_set_slot_bank(target_slot, bank);
            if (err == ESP_OK) {
                *out_bank = bank;
                return ESP_OK;
            }
            return err;
        }
        if (cancelled) { *out_bank = 0; return OTA_ERR_CANCELED; }
        if (fatal) { *out_bank = 0; return err; }
    }
    *out_bank = 0;
    return ESP_FAIL;
}

/*---------------- 首启自检与回滚 ----------------*/

static void promote_next_seq(void)
{
    uint32_t next = get_u32_key("next_seq");
    if (next) {
        set_cur_seq(next);
        set_u32_key("next_seq", 0);
        lock();
        s_status.current_seq = next;
        unlock();
    }
}

static bool self_test_run(void)
{
    ESP_LOGW(TAG, "PENDING_VERIFY: running first-boot self-test");

    bool nvs_ok = false;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_u32(h, "selftest", 1) == ESP_OK && nvs_commit(h) == ESP_OK) {
            uint32_t v = 0;
            nvs_ok = nvs_get_u32(h, "selftest", &v) == ESP_OK && v == 1;
        }
        nvs_close(h);
    }

    char bank = asset_store_active_bank_char();
    bool lfs_ok = asset_store_is_mounted() && asset_store_verify_bank(bank, true) == ESP_OK;
    bool font_ok = ui_fonts_from_littlefs();
    bool bm_ok = ui_bitmap_font_ready();

    int cnt = 0;
    const ui_pet_frame_t *fr = ui_pet_frames_group(UI_PET_GROUP_IDLE, &cnt, NULL);
    bool pet_ok = fr && cnt >= 4 && fr[0].data && fr[0].size > 0;
    if (pet_ok) {
        s3_hd_p4i_info_t info;
        pet_ok = s3_hd_p4i_info(fr[0].data, fr[0].size, &info);
    }

    ESP_LOGI(TAG, "self-test: nvs=%d lfs_bank_%c=%d font18=%d bitmap=%d pet=%d",
             nvs_ok, bank, lfs_ok, font_ok, bm_ok, pet_ok);

    if (nvs_ok && lfs_ok && font_ok && bm_ok && pet_ok) {
        if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
            promote_next_seq();
            lock();
            s_status.pending_verify = false;
            s_status.state = OTA_ST_IDLE;
            s_status.last_error[0] = '\0';
            unlock();
            ESP_LOGW(TAG, "self-test PASSED -> marked VALID");
            return true;
        }
    }

    set_error_saved(OTA_ST_FAILED, "首启自检失败，回滚旧固件");
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_ota_mark_app_invalid_rollback_and_reboot();
    return false;
}

/*---------------- 下载升级主流程 ----------------*/

static bool running_is_updatable(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st = ESP_OTA_IMG_NEW;
    if (!run || esp_ota_get_state_partition(run, &st) != ESP_OK) return false;
    return st == ESP_OTA_IMG_VALID || st == ESP_OTA_IMG_UNDEFINED;
}

static esp_err_t do_start_update(void)
{
    if (s_status.pending_verify) {
        set_error_saved(OTA_ST_FAILED, "PENDING_VERIFY 状态禁止再次 OTA");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_status.state == OTA_ST_READY_TO_REBOOT) {
        return ESP_OK;   /* 已切好目标槽，等待用户重启 */
    }
    if (!wifi_net_is_connected()) {
        set_state(OTA_ST_FAILED, "Wi-Fi 未连接");
        return ESP_ERR_INVALID_STATE;
    }
    s_cancel = false;

    if (!s_has_cand) {
        set_state(OTA_ST_CHECKING, NULL);
        esp_err_t err = do_check_manifest(false);
        if (err != ESP_OK || !s_has_cand) return err != ESP_OK ? err : ESP_ERR_NOT_FOUND;
    }

    if (!running_is_updatable()) {
        set_error_saved(OTA_ST_FAILED, "当前运行镜像未确认 VALID，拒绝 OTA");
        return ESP_ERR_INVALID_STATE;
    }

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (!target || target == run || target->size < s_cand.size_bytes) {
        set_error_saved(OTA_ST_FAILED, "目标 OTA 槽无效");
        return ESP_ERR_INVALID_SIZE;
    }

    set_state(OTA_ST_QUIESCING, NULL);
    app_ota_set_quiescing(true);
    vTaskDelay(pdMS_TO_TICKS(800));

    size_t int_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "pre-OTA mem: internal free=%u largest=%u PSRAM free=%u",
             (unsigned)int_free, (unsigned)int_largest, (unsigned)psram_free);
    if (int_largest < (size_t)CONFIG_HMI_OTA_MIN_INTERNAL_KB * 1024 ||
        psram_free < (size_t)CONFIG_HMI_OTA_MIN_PSRAM_KB * 1024) {
        set_error_saved(OTA_ST_FAILED, "内存门限未达标，未擦写槽位");
        app_ota_set_quiescing(false);
        return ESP_ERR_NO_MEM;
    }

    char target_bank = asset_store_active_bank_char();
    if (s_cand.has_assets) {
        esp_err_t aerr = do_stage_assets(&s_cand, &target_bank);
        if (aerr != ESP_OK || !target_bank) {
            app_ota_set_quiescing(false);
            set_error_saved(aerr == OTA_ERR_CANCELED ? OTA_ST_IDLE : OTA_ST_FAILED,
                            aerr == OTA_ERR_CANCELED ? "已取消升级" : "资源 bank staging 失败，未写固件");
            return aerr;
        }
    } else {
        int target_slot = target->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1 ? 1 : 0;
        target_bank = asset_store_slot_bank(target_slot) ? 'b' : 'a';
        char fprobe[64];
        asset_store_bank_dir(target_bank, fprobe, sizeof(fprobe));
        strncat(fprobe, "/UI_FONT_18.bin", sizeof(fprobe) - strlen(fprobe) - 1);
        if (access(fprobe, F_OK) != 0) {
            target_bank = asset_store_active_bank_char();
        }
        asset_store_set_slot_bank(target_slot, target_bank);
    }

    lock();
    s_status.asset_bank[0] = target_bank;
    s_status.asset_bank[1] = '\0';
    s_status.state = OTA_ST_DOWNLOADING;
    s_status.progress_pct = 0;
    unlock();
    ESP_LOGW(TAG, "OTA download start: seq=%u size=%u target=%s bank_%c "
             "(internal free=%u largest=%u PSRAM free=%u)",
             s_cand.release_seq, (unsigned)s_cand.size_bytes, target->label,
             target_bank, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    int url_idx = 0;
    esp_err_t err = ESP_FAIL;
    const char *last_fail_reason = "固件下载失败";
    for (int attempt = 0; attempt < 3; attempt++) {
        if (s_cancel) { err = OTA_ERR_CANCELED; break; }
        const char *url = s_cand.urls[url_idx % s_cand.url_count];
        url_idx++;
        if (strncmp(url, "https://", 8) == 0 && !wifi_net_time_synced()) {
            ESP_LOGW(TAG, "skip https URL until SNTP time synced");
            continue;
        }
        lock();
        s_status.state = OTA_ST_DOWNLOADING;
        s_status.progress_pct = 0;
        unlock();

        bool fatal = false, cancelled = false;
        err = download_firmware_once(url, target, &s_cand, &fatal, &cancelled);
        if (err == ESP_OK) break;
        if (cancelled) { last_fail_reason = "已取消升级"; break; }
        if (fatal) { last_fail_reason = "固件完整性/安全校验失败"; break; }
        ESP_LOGW(TAG, "firmware attempt %d failed (%s), retry from scratch", attempt + 1, esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(2000 * (attempt + 1)));
    }

    app_ota_set_quiescing(false);
    if (err != ESP_OK) {
        if (err != OTA_ERR_CANCELED) {
            set_error_saved(OTA_ST_FAILED, last_fail_reason);
        } else {
            set_state(OTA_ST_IDLE, last_fail_reason);
        }
        return err;
    }

    int target_slot = target->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1 ? 1 : 0;
    if (target_bank) {
        err = asset_store_set_slot_bank(target_slot, target_bank);
        if (err != ESP_OK) {
            set_error_saved(OTA_ST_FAILED, "资源 bank 绑定写入失败，未切换启动槽");
            return err;
        }
    }

    set_u32_key("next_seq", s_cand.release_seq);
    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        set_error_saved(OTA_ST_FAILED, "esp_ota_set_boot_partition 失败");
        return err;
    }

    s_has_cand = false;
    lock();
    s_status.state = OTA_ST_READY_TO_REBOOT;
    s_status.progress_pct = 100;
    s_status.target_seq = s_cand.release_seq;
    s_status.last_error[0] = '\0';
    unlock();
    ESP_LOGW(TAG, "READY_TO_REBOOT -> %s seq=%u bank_%c (waiting user confirm)",
             target->label, s_cand.release_seq, target_bank);
    ui_post_evt(UI_EVT_TOAST, 0, "固件已就绪，重启完成升级");
    return ESP_OK;
}

static void ota_task_fn(void *arg)
{
    (void)arg;
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t ostate = ESP_OTA_IMG_UNDEFINED;
    if (run) esp_ota_get_state_partition(run, &ostate);

    if (ostate == ESP_OTA_IMG_PENDING_VERIFY) {
        lock();
        s_status.pending_verify = true;
        unlock();
        self_test_run();
        for (;;) vTaskDelay(pdMS_TO_TICKS(60000));
    }

    /* USB 首次刷入双 OTA 槽且 otadata 为空时状态为 UNDEFINED：确认基线有效。 */
    if (ostate == ESP_OTA_IMG_UNDEFINED && run &&
        (run->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0 || run->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1)) {
        esp_ota_mark_app_valid_cancel_rollback();
    } else if (ostate == ESP_OTA_IMG_VALID) {
        promote_next_seq();
    }

    bool boot_check_enabled = CONFIG_HMI_OTA_BOOT_CHECK;
    int64_t boot_due_us = esp_timer_get_time() + 20LL * 1000000;
    uint8_t cmd;
    for (;;) {
        bool got = xQueueReceive(s_cmd_q, &cmd, pdMS_TO_TICKS(500)) == pdTRUE;
        if (got) {
            if (cmd == CMD_CHECK) {
                int64_t now = esp_timer_get_time();
                if (now - s_last_manual_check_us < 30LL * 1000000) {
                    ESP_LOGI(TAG, "manual check rate-limited (<30s)");
                    continue;
                }
                if (wifi_net_is_connected() && s_status.state != OTA_ST_DOWNLOADING &&
                    s_status.state != OTA_ST_STAGING_ASSETS) {
                    s_last_manual_check_us = now;
                    set_state(OTA_ST_CHECKING, NULL);
                    do_check_manifest(false);
                } else {
                    set_state(OTA_ST_CHECK_FAILED, "Wi-Fi 未连接或正忙");
                }
            } else if (cmd == CMD_UPDATE) {
                do_start_update();
            }
            continue;
        }
        if (boot_check_enabled && esp_timer_get_time() >= boot_due_us) {
            boot_check_enabled = false;
            if (!s_status.pending_verify && s_status.state != OTA_ST_READY_TO_REBOOT) {
                if (wifi_net_is_connected()) {
                    set_state(OTA_ST_CHECKING, NULL);
                    if (do_check_manifest(true) == ESP_OK && s_status.state == OTA_ST_UPDATE_AVAILABLE) {
                        ui_post_evt(UI_EVT_TOAST, 0, "发现新版本固件，点状态卡查看");
                    }
                } else {
                    ESP_LOGI(TAG, "boot OTA check skipped: Wi-Fi offline");
                }
            }
        }
    }
}

esp_err_t ota_manager_init(void)
{
    if (s_lock) return ESP_OK;
    if (sodium_init() < 0) ESP_LOGW(TAG, "sodium_init failed");
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        uint32_t v;
        if (nvs_get_u32(h, "cur_seq", &v) != ESP_OK) {
            nvs_set_u32(h, "cur_seq", CONFIG_HMI_OTA_CURRENT_SEQ);
            nvs_commit(h);
        }
        nvs_close(h);
    }

    s_lock = xSemaphoreCreateMutex();
    s_cmd_q = xQueueCreate(4, sizeof(uint8_t));
    if (!s_lock || !s_cmd_q) return ESP_ERR_NO_MEM;

    memset(&s_status, 0, sizeof(s_status));
    s_status.state = OTA_ST_IDLE;
    s_status.current_seq = get_cur_seq();
    copy_str(s_status.channel, sizeof(s_status.channel), CONFIG_HMI_OTA_CHANNEL);
    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc) copy_str(s_status.running_version, sizeof(s_status.running_version), desc->version);
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (run) {
        if (run->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1) copy_str(s_status.run_slot, sizeof(s_status.run_slot), "ota_1");
        else if (run->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0) copy_str(s_status.run_slot, sizeof(s_status.run_slot), "ota_0");
        else copy_str(s_status.run_slot, sizeof(s_status.run_slot), run->label);
    }
    /* 面板打开即显示当前资源 bank；此前只在下载开始时才写入 asset_bank，
     * 首屏会显示空的 bank。 */
    char active_bank = asset_store_active_bank_char();
    s_status.asset_bank[0] = (active_bank == 'a' || active_bank == 'b') ? active_bank : 'a';
    s_status.asset_bank[1] = '\0';
    nvs_handle_t rh;
    if (nvs_open(NVS_NS, NVS_READONLY, &rh) == ESP_OK) {
        size_t l = sizeof(s_status.last_error);
        nvs_get_str(rh, "last_err", s_status.last_error, &l);
        nvs_close(rh);
    }

    if (xTaskCreatePinnedToCore(ota_task_fn, "ota_mgr", 12288, NULL, 3, NULL, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "ota manager started (cur_seq=%u, slot=%s)", s_status.current_seq, s_status.run_slot);
    return ESP_OK;
}

void ota_manager_get_status(ota_status_t *out)
{
    if (!out) return;
    lock();
    *out = s_status;
    unlock();
}

esp_err_t ota_manager_request_check(void)
{
    if (!s_cmd_q) return ESP_ERR_INVALID_STATE;
    if (s_status.pending_verify || s_status.state == OTA_ST_READY_TO_REBOOT ||
        s_status.state == OTA_ST_DOWNLOADING || s_status.state == OTA_ST_STAGING_ASSETS ||
        s_status.state == OTA_ST_CHECKING) return ESP_ERR_INVALID_STATE;
    uint8_t cmd = CMD_CHECK;
    return xQueueSend(s_cmd_q, &cmd, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t ota_manager_start_update(void)
{
    if (!s_cmd_q) return ESP_ERR_INVALID_STATE;
    if (s_status.pending_verify) return ESP_ERR_INVALID_STATE;
    if (s_status.state == OTA_ST_READY_TO_REBOOT) return ESP_OK;
    if (s_status.state == OTA_ST_DOWNLOADING || s_status.state == OTA_ST_STAGING_ASSETS ||
        s_status.state == OTA_ST_QUIESCING || s_status.state == OTA_ST_CHECKING) return ESP_ERR_INVALID_STATE;
    uint8_t cmd = CMD_UPDATE;
    return xQueueSend(s_cmd_q, &cmd, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

void ota_manager_request_cancel(void)
{
    s_cancel = true;
}

bool ota_manager_is_quiescing(void)
{
    return app_ota_is_quiescing();
}
