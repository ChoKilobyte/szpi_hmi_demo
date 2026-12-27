#!/usr/bin/env bash
# 最后一次 USB 迁移刷机：单 factory(10M) -> ota_0/ota_1(各 6M) + otadata + LittleFS。
# 用法：
#   bash tools/flash_ota_migration.sh /dev/ttyUSB0 [可选:ota_nvs.bin]
# 前置：
#   1. bash /home/chobytes/scripts/esp-build-wt.sh <工程根>
#   2. python3 tools/gen_ota_assets.py   （生成 build/ota_assets/littlefs-assets.bin）
# 注意：脚本会先整片备份 16MB Flash 到当前目录，不擦除 0x9000 的 NVS。
set -euo pipefail

PORT="${1:?用法: flash_ota_migration.sh <PORT> [ota_nvs.bin]}"
NVS_IMG="${2:-}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$ROOT/build"
LFS_IMG="$ROOT/build/ota_assets/littlefs-assets.bin"
BACKUP="$PWD/flash_backup_$(date +%Y%m%d_%H%M%S)_16MB.bin"

export IDF_SKIP_CHECK_SUBMODULES=1
export PATH=/usr/bin:/bin:/usr/local/bin
source /home/chobytes/esp/esp-idf/export.sh >/dev/null 2>&1

for f in "$BUILD/bootloader/bootloader.bin" "$BUILD/partition_table/partition-table.bin" \
         "$BUILD/szpi_hmi_demo.bin" "$BUILD/ota_data_initial.bin" "$LFS_IMG"; do
    [ -f "$f" ] || { echo "缺少产物: $f"; exit 1; }
done

echo "==> 1/4 备份整片 16MB Flash 到 $BACKUP（请勿断电）"
python -m esptool --chip esp32s3 -p "$PORT" read_flash 0 0x1000000 "$BACKUP"

echo "==> 2/4 清除旧 10MB factory 尾部覆盖到的 otadata 区域 (0xC10000, 0x2000)"
python -m esptool --chip esp32s3 -p "$PORT" erase_region 0xC10000 0x2000

echo "==> 3/4 写入 bootloader / 分区表 / 初始 otadata / ota_0+ota_1 基线 / LittleFS 双 bank"
python -m esptool --chip esp32s3 -p "$PORT" -b 460800 \
    write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m \
    0x0      "$BUILD/bootloader/bootloader.bin" \
    0x8000   "$BUILD/partition_table/partition-table.bin" \
    0xC10000 "$BUILD/ota_data_initial.bin" \
    0x10000  "$BUILD/szpi_hmi_demo.bin" \
    0x610000 "$BUILD/szpi_hmi_demo.bin" \
    0xC12000 "$LFS_IMG"

if [ -n "$NVS_IMG" ]; then
    echo "==> 4/4 写入显式指定的 NVS 配置镜像到 0x9000（会替换 NVS，请确认已备份）"
    python -m esptool --chip esp32s3 -p "$PORT" write_flash 0x9000 "$NVS_IMG"
else
    echo "==> 4/4 跳过 NVS 写入，保留原 0x9000 Wi-Fi/校准配置"
fi

echo "完成。首次启动基线后，请立即做一次不插 USB 的小版本 OTA 闭环验证。"
