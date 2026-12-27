#include "asset_store.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "sodium.h"

static const char *TAG = "asset_store";

#define NVS_NS "ota_state"
#define ASSETS_BASE "/assets"
#define MAX_MANIFEST_BYTES (16 * 1024)

static const char *const REQUIRED_FILES[] = {
    "UI_FONT_18.bin",
    "bitmap_font.bin",
    "pet/idle_00.p4i", "pet/idle_01.p4i", "pet/idle_02.p4i", "pet/idle_03.p4i",
    "pet/waiting_00.p4i", "pet/waiting_01.p4i", "pet/waiting_02.p4i", "pet/waiting_03.p4i",
    "pet/jumping_00.p4i", "pet/jumping_01.p4i", "pet/jumping_02.p4i", "pet/jumping_03.p4i",
};
#define REQUIRED_COUNT (sizeof(REQUIRED_FILES) / sizeof(REQUIRED_FILES[0]))

static bool s_mounted;
static char s_active_bank = 'a';
static char s_font18_path[64];
static char s_bitmap_path[64];

static char bank_char_or_default(int v, int slot_idx)
{
    if (v == 0 || v == 1) return v ? 'b' : 'a';
    return slot_idx == 1 ? 'b' : 'a';
}

int asset_store_slot_bank(int slot_idx)
{
    nvs_handle_t h;
    uint8_t val = 0xFF;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, slot_idx == 1 ? "ota1_bank" : "ota0_bank", &val) != ESP_OK) {
            val = 0xFF;
        }
        nvs_close(h);
    }
    char c = bank_char_or_default(val, slot_idx);
    return c == 'b' ? 1 : 0;
}

esp_err_t asset_store_set_slot_bank(int slot_idx, char bank)
{
    if (bank != 'a' && bank != 'b') return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, slot_idx == 1 ? "ota1_bank" : "ota0_bank", bank == 'b' ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static int running_slot_index(void)
{
    const esp_partition_t *p = esp_ota_get_running_partition();
    if (p && p->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1) return 1;
    return 0;
}

static void refresh_paths(void)
{
    char dir[32];
    snprintf(dir, sizeof(dir), ASSETS_BASE "/bank_%c", s_active_bank);
    snprintf(s_font18_path, sizeof(s_font18_path), "%s/UI_FONT_18.bin", dir);
    snprintf(s_bitmap_path, sizeof(s_bitmap_path), "%s/bitmap_font.bin", dir);
}

void asset_store_bank_dir(char bank, char *out, size_t out_len)
{
    if (out && out_len) snprintf(out, out_len, ASSETS_BASE "/bank_%c", bank == 'b' ? 'b' : 'a');
}

void asset_store_manifest_path(char bank, char *out, size_t out_len)
{
    if (out && out_len) snprintf(out, out_len, ASSETS_BASE "/manifest_%c.json", bank == 'b' ? 'b' : 'a');
}

char asset_store_active_bank_char(void) { return s_active_bank; }

char asset_store_staging_bank_char(void)
{
    int target_slot = 1 - running_slot_index();
    char bound = asset_store_slot_bank(target_slot) ? 'b' : 'a';
    if (bound == s_active_bank) {
        return s_active_bank == 'a' ? 'b' : 'a';
    }
    return bound;
}

bool asset_store_is_mounted(void) { return s_mounted; }

const char *asset_store_font18_path(void) { return s_font18_path; }

const char *asset_store_bitmap_font_path(void) { return s_bitmap_path; }

bool asset_store_pet_path(const char *filename, char *out, size_t out_len)
{
    if (!filename || !out || out_len < 40) return false;
    snprintf(out, out_len, ASSETS_BASE "/bank_%c/pet/%s", s_active_bank, filename);
    return true;
}

esp_err_t asset_store_init(void)
{
    if (s_mounted) return ESP_OK;
    if (sodium_init() < 0) ESP_LOGE(TAG, "sodium_init failed");
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "nvs_flash_init: %s", esp_err_to_name(err));
    }

    /* 先按运行槽选定默认 bank 与路径：即使挂载失败，后续资源加载也会
     * 打开确定路径并快速走各自兜底，而不是使用空路径。 */
    int slot = running_slot_index();
    s_active_bank = asset_store_slot_bank(slot) ? 'b' : 'a';
    refresh_paths();

    esp_vfs_littlefs_conf_t conf = {
        .base_path = ASSETS_BASE,
        .partition_label = "assets",
        .partition = NULL,
        .format_if_mount_failed = false,
        .read_only = false,
        .dont_mount = false,
        .grow_on_mount = true,
    };
    err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "LittleFS mount failed (%s), formatting once (blank/corrupt fs)",
                 esp_err_to_name(err));
        esp_littlefs_format("assets");
        err = esp_vfs_littlefs_register(&conf);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LittleFS register failed: %s", esp_err_to_name(err));
        return err;
    }
    s_mounted = true;

    size_t total = 0, used = 0;
    if (esp_littlefs_info("assets", &total, &used) == ESP_OK) {
        ESP_LOGI(TAG, "LittleFS mounted: total=%u used=%u free=%u", (unsigned)total,
                 (unsigned)used, (unsigned)(total > used ? total - used : 0));
    }

    char dir[32], probe[96];
    asset_store_bank_dir(s_active_bank, dir, sizeof(dir));
    snprintf(probe, sizeof(probe), "%s/UI_FONT_18.bin", dir);
    if (access(probe, F_OK) != 0) {
        char other = s_active_bank == 'a' ? 'b' : 'a';
        asset_store_bank_dir(other, dir, sizeof(dir));
        snprintf(probe, sizeof(probe), "%s/UI_FONT_18.bin", dir);
        if (access(probe, F_OK) == 0) {
            ESP_LOGW(TAG, "bank bound to running slot incomplete, using bank_%c for this boot", other);
            s_active_bank = other;
        }
    }
    refresh_paths();
    ESP_LOGI(TAG, "running slot ota_%d -> active asset bank_%c", slot, s_active_bank);
    return ESP_OK;
}

static bool sha256_of_file(const char *path, char out_hex[65])
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    crypto_hash_sha256_state st;
    crypto_hash_sha256_init(&st);
    uint8_t *buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!buf) {
        fclose(f);
        return false;
    }
    size_t n;
    while ((n = fread(buf, 1, 4096, f)) > 0) {
        crypto_hash_sha256_update(&st, buf, (unsigned long long)n);
    }
    bool ok = !ferror(f);
    heap_caps_free(buf);
    fclose(f);
    if (!ok) return false;
    uint8_t digest[32];
    crypto_hash_sha256_final(&st, digest);
    for (int i = 0; i < 32; i++) snprintf(out_hex + i * 2, 3, "%02x", digest[i]);
    out_hex[64] = '\0';
    return true;
}

esp_err_t asset_store_verify_bank(char bank, bool check_sha)
{
    if (bank != 'a' && bank != 'b') return ESP_ERR_INVALID_ARG;
    char mpath[64];
    asset_store_manifest_path(bank, mpath, sizeof(mpath));
    FILE *f = fopen(mpath, "rb");
    if (!f) {
        ESP_LOGE(TAG, "missing manifest %s", mpath);
        return ESP_ERR_NOT_FOUND;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > MAX_MANIFEST_BYTES) {
        fclose(f);
        return ESP_ERR_INVALID_SIZE;
    }
    char *json = heap_caps_calloc(1, (size_t)sz + 1,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!json) json = heap_caps_calloc(1, (size_t)sz + 1,
                                       MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!json) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    size_t rd = fread(json, 1, (size_t)sz, f);
    fclose(f);
    if (rd != (size_t)sz) {
        heap_caps_free(json);
        return ESP_FAIL;
    }
    cJSON *root = cJSON_Parse(json);
    heap_caps_free(json);
    if (!root) return ESP_ERR_INVALID_RESPONSE;

    esp_err_t ret = ESP_ERR_NOT_FOUND;
    cJSON *abi = cJSON_GetObjectItemCaseSensitive(root, "asset_abi");
    cJSON *files = cJSON_GetObjectItemCaseSensitive(root, "files");
    if (!cJSON_IsNumber(abi) || abi->valueint != ASSET_ABI_VERSION || !cJSON_IsArray(files)) {
        ESP_LOGE(TAG, "manifest abi/files invalid for bank_%c", bank);
        ret = ESP_ERR_NOT_SUPPORTED;
        goto done;
    }

    char bdir[32];
    asset_store_bank_dir(bank, bdir, sizeof(bdir));
    for (size_t i = 0; i < REQUIRED_COUNT; i++) {
        bool found = false;
        cJSON *it;
        cJSON_ArrayForEach(it, files) {
            cJSON *jp = cJSON_GetObjectItemCaseSensitive(it, "path");
            if (cJSON_IsString(jp) && strcmp(jp->valuestring, REQUIRED_FILES[i]) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            ESP_LOGE(TAG, "manifest missing entry %s", REQUIRED_FILES[i]);
            goto done;
        }

        char fpath[128];
        snprintf(fpath, sizeof(fpath), "%s/%s", bdir, REQUIRED_FILES[i]);
        struct stat st;
        if (stat(fpath, &st) != 0 || st.st_size <= 0) {
            ESP_LOGE(TAG, "missing asset file %s", fpath);
            goto done;
        }
        if (check_sha) {
            char expected[80] = {0}, actual[65] = {0};
            /* find entry again to get size & sha256 */
            cJSON_ArrayForEach(it, files) {
                cJSON *jp = cJSON_GetObjectItemCaseSensitive(it, "path");
                if (cJSON_IsString(jp) && strcmp(jp->valuestring, REQUIRED_FILES[i]) == 0) {
                    cJSON *js = cJSON_GetObjectItemCaseSensitive(it, "size");
                    cJSON *jh = cJSON_GetObjectItemCaseSensitive(it, "sha256");
                    if (cJSON_IsNumber(js) && (long long)st.st_size != (long long)js->valuedouble) {
                        ESP_LOGE(TAG, "size mismatch %s", fpath);
                        goto done;
                    }
                    if (cJSON_IsString(jh) && strlen(jh->valuestring) == 64) {
                        snprintf(expected, sizeof(expected), "%s", jh->valuestring);
                    }
                    break;
                }
            }
            if (strlen(expected) != 64 || !sha256_of_file(fpath, actual) ||
                strcasecmp(actual, expected) != 0) {
                ESP_LOGE(TAG, "sha256 mismatch %s", fpath);
                ret = ESP_ERR_INVALID_CRC;
                goto done;
            }
        }
    }
    ret = ESP_OK;
done:
    cJSON_Delete(root);
    return ret;
}

void asset_store_remove_bank_files(char bank)
{
    if (bank != 'a' && bank != 'b') return;
    char bdir[32];
    asset_store_bank_dir(bank, bdir, sizeof(bdir));
    for (size_t i = 0; i < REQUIRED_COUNT; i++) {
        char p[128];
        snprintf(p, sizeof(p), "%s/%s", bdir, REQUIRED_FILES[i]);
        unlink(p);
    }
}
