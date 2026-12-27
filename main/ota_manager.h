#pragma once

/*
 * ota_manager —— 双槽固件 OTA 状态机（esp_http_client + esp_ota_*）
 *
 * 能力：Ed25519 manifest 验签、LAN HTTP / VPS HTTPS(Token) 双通道、产品/硬件/
 * 分区布局/ABI 兼容检查、release_seq 防降级、流式 SHA-256 与精确长度校验、
 * 首包芯片与安全版本检查、资源 bank 事务 staging、首启 PENDING_VERIFY 自检
 * 与失败回滚（esp_ota_mark_app_*_rollback*）。
 */

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OTA_ST_IDLE = 0,
    OTA_ST_CHECKING,
    OTA_ST_NO_UPDATE,
    OTA_ST_UPDATE_AVAILABLE,
    OTA_ST_CHECK_FAILED,
    OTA_ST_QUIESCING,
    OTA_ST_STAGING_ASSETS,
    OTA_ST_DOWNLOADING,
    OTA_ST_VERIFYING,
    OTA_ST_READY_TO_REBOOT,
    OTA_ST_FAILED,
} ota_state_t;

typedef struct {
    ota_state_t state;
    bool pending_verify;        /* 当前运行镜像处于 PENDING_VERIFY 首启自检中 */
    bool has_candidate;         /* 已通过验签且有新版本的候选包 */
    uint32_t current_seq;       /* 当前已确认 release_seq */
    uint32_t target_seq;        /* 候选/就绪目标 release_seq */
    uint32_t progress_pct;      /* 下载进度 0..100 */
    char running_version[32];   /* 当前固件版本字符串 */
    char target_version[32];
    char channel[16];
    char run_slot[12];          /* ota_0 / ota_1 / factory */
    char asset_bank[4];         /* 目标资源 bank */
    char last_error[112];       /* 最近一次失败/异常原因（UI 可读，无 Token） */
    char notes[144];            /* 发布说明摘要 */
} ota_status_t;

/* 创建状态锁/命令队列与 Core 1 OTA 任务（在 Wi-Fi 启动后调用）。
 * 若运行槽处于 PENDING_VERIFY，任务只执行首启自检并确认或回滚。 */
esp_err_t ota_manager_init(void);

void ota_manager_get_status(ota_status_t *out);

/* 手动触发异步检查（30s 内重复触发会被忽略）。返回 ESP_OK 表示已受理。 */
esp_err_t ota_manager_request_check(void);

/* 异步下载并升级：有已验证候选包直接下载，否则先检查再下载。 */
esp_err_t ota_manager_start_update(void);

void ota_manager_request_cancel(void);

/* OTA 业务静默标志（下载/资源写入期间为 true）。 */
bool ota_manager_is_quiescing(void);

/* 由 main.c 实现的业务静默/恢复入口（停 AirPlay、禁自重启、暂停 ALS/PTT）。 */
void app_ota_set_quiescing(bool quiesce);
bool app_ota_is_quiescing(void);

#ifdef __cplusplus
}
#endif
