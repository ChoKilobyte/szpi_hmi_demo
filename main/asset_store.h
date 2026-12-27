#pragma once

/*
 * asset_store —— LittleFS 挂载与双资源 bank（bank_a / bank_b）管理
 *
 * 目录布局（架构_OTA空中升级.md §4.3）：
 *   /assets/bank_a/UI_FONT_18.bin, bitmap_font.bin, pet/ 下的 12 个 .p4i 文件
 *   /assets/bank_b/...
 *   /assets/manifest_a.json, manifest_b.json
 * 应用槽与 bank 的绑定保存在 NVS namespace "ota_state"（ota0_bank / ota1_bank，
 * 值 0=bank_a, 1=bank_b）；默认 ota_0→bank_a、ota_1→bank_b。回滚旧槽时仍读旧 bank。
 */

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ASSET_ABI_VERSION   1

/* 挂载 LittleFS（base_path="/assets"）并选定当前运行槽对应的资源 bank。
 * 可在 app_main 早期调用；内部确保 nvs_flash_init。 */
esp_err_t asset_store_init(void);

bool asset_store_is_mounted(void);

/* 当前选中的 bank 字符（'a' 或 'b'）。 */
char asset_store_active_bank_char(void);

/* OTA 固件将写入的备用资源 bank 字符（避开当前活动 bank）。 */
char asset_store_staging_bank_char(void);

/* 查询/设置某个应用槽（0=ota_0, 1=ota_1）绑定的 bank（0='a', 1='b'）。 */
int  asset_store_slot_bank(int slot_idx);
esp_err_t asset_store_set_slot_bank(int slot_idx, char bank);

/* 返回静态字符串，勿释放："/assets/bank_x/UI_FONT_18.bin" 等。 */
const char *asset_store_font18_path(void);
const char *asset_store_bitmap_font_path(void);
bool asset_store_pet_path(const char *filename, char *out, size_t out_len);
void asset_store_bank_dir(char bank, char *out, size_t out_len);
void asset_store_manifest_path(char bank, char *out, size_t out_len);

/* 校验某 bank 的 manifest、asset_abi 及 15 个必备文件；check_sha=true 时逐文件核对 SHA-256。 */
esp_err_t asset_store_verify_bank(char bank, bool check_sha);

/* 删除某 bank 中由 manifest 列出的暂存文件（用于资源 staging 失败清理，不影响其它 bank）。 */
void asset_store_remove_bank_files(char bank);

#ifdef __cplusplus
}
#endif
