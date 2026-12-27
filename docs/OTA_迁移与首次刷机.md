# 小安 OTA 空中升级：实施、迁移与首次刷机指南

> 对应设计文档：`/home/chobytes/毕业设计/02-设计文档/架构_OTA空中升级.md`（§3、§4、§5、§6、§7、§10、§11）。
> 本工程已落地应用端 OTA 闭环与资源外置；本文记录改动清单、分区表、工具用法、最后一次 USB 迁移步骤、真机验收点与遗留风险。
> 本文实施未执行 `git commit`，也未对真机烧录或启用不可逆 eFuse。

## 1. 改动文件清单

### 修改
- `partitions.csv`：改为 6 MiB 双 OTA 槽 + `otadata` + LittleFS（延续此前工作区已开始的改动）。
- `sdkconfig` / `sdkconfig.defaults`：保留此前工作区已有的 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`、
  `CONFIG_APP_ROLLBACK_ENABLE=y`（工作区原有的 Wi-Fi 默认值改动保持不动）。
- `main/idf_component.yml`：新增并锁定 `joltwallet/littlefs: "1.23.4"` 与 `espressif/libsodium: "1.0.22~1"`
  （`dependencies.lock` 由组件管理器同步更新）。
- `main/Kconfig.projbuild`：新增菜单「OTA 空中升级」：`HMI_OTA_LAN_BASE_URL`、`HMI_OTA_VPS_BASE_URL`、
  `HMI_OTA_CHANNEL`、`HMI_OTA_MANIFEST_PUBKEY`（默认开发/发布公钥 hex，见下文密钥位置）、
  `HMI_OTA_VPS_TOKEN`、`HMI_OTA_CURRENT_SEQ`（默认 1）、`HMI_OTA_BOOT_CHECK`（默认 y）、
  `HMI_OTA_MIN_INTERNAL_KB`（默认 32 KiB）、`HMI_OTA_MIN_PSRAM_KB`（默认 2048 KiB）。
- `main/CMakeLists.txt`：移除 `font_alipuhui20.c`、`ui_bitmap_font_data.c`、`target_add_binary_data(UI_FONT_18.bin)`
  和 12 个 P4I 嵌入；改为编译 `font_alipuhui20_small.c`、`asset_store.c`、`ota_manager.c`、`ota_ui.c`。
  旧告警 80px GIF（约 83 KB）按文档第一阶段要求保留在应用内。
- `main/ui_fonts.c` / `ui_fonts.h`：由只读内存 lv_fs 改为 VFS 文件句柄 lv_fs，从当前活动 bank 的
  `UI_FONT_18.bin` 加载；保留元数据迁移到 PSRAM 的逻辑；失败退回内嵌小字符集 20 号兜底字库。
- `main/ui_bitmap_font.c` / `ui_bitmap_font.h`：3 套 4bpp 字库改为从 LittleFS `bitmap_font.bin` 加载到 PSRAM
  （`ui_bitmap_font_load()`），绘制与查表逻辑不变。
- `main/ui_pet_frames.c` / `ui_pet_frames.h`：改为按动作组（4 帧，约 70 KiB）从 LittleFS 读取 P4I 到 PSRAM
  有界单组缓存，切组先读新组再释放旧缓冲，失败 5s 冷却重试并给调用方 NULL 帧走静态占位；加互斥锁。
- `main/ui_hd_home.c`：宠物帧组接口适配；OTA 业务静默期间暂停宠物帧推进；「状态详情」卡片右上新增
  「检查更新」按钮，点击打开 OTA LVGL 面板（`ota_ui_open()`）。
- `main/main.c`：启动早期挂载 LittleFS、加载字库，Wi-Fi 启动后启动 OTA 管理器；实现
  `app_ota_set_quiescing()` / `app_ota_is_quiescing()`（停 AirPlay 服务并阻止自动重启、通过公开接口
  `auto_als_notify_screen` 暂停/恢复自动亮度采样、屏蔽新 PTT）。未改 `audio_*.c`、`auto_als.c`、`als_*.c` 逻辑。
- `main/wifi_net.c`：遇到 `ESP_ERR_NVS_NEW_VERSION_FOUND` 不再 `nvs_flash_erase()` 整片擦除 NVS（防止新版
  写过数据后回滚旧版时清空 Wi-Fi/校准配置）；仅 `NO_FREE_PAGES` 保留原页耗尽恢复。
- `dependencies.lock`：组件管理器自动更新（LittleFS 与显式声明的 libsodium 锁定）。

### 新增（源码与工具）
- `main/asset_store.h` / `main/asset_store.c`：LittleFS 挂载到 `/assets`（分区标签 `assets`）、双 bank 选择与
  槽位绑定（NVS `ota_state.ota0_bank/ota1_bank`，默认 `ota_0→bank_a`、`ota_1→bank_b`）、逐 bank manifest +
  15 个必备文件大小/SHA-256 校验、失败文件清理。首次挂载失败（空片/未格式化）才格式化一次。
- `main/ota_manager.h` / `main/ota_manager.c`：OTA 状态机与 Core 1 低优先级任务（12 KiB 栈）。
- `main/ota_ui.h` / `main/ota_ui.c`：LVGL 顶层「系统更新」面板（版本/槽位/bank/seq、状态与进度、发布说明、
  检查 / 升级 / 重启或取消 / 关闭稍后重启），`lv_timer` 周期刷新，OTA 线程不直接碰 LVGL 对象。
- `main/font_alipuhui20_small.c`：由脚本生成的 20 号小字符集兜底字库（1123 字形，bitmap 175,467 B，
  rodata 估算约 191 KB，< 256 KiB 预算）；原 `main/font_alipuhui20.c`（5.49 MB）保留作源文件但不再编译。
- `tools/subset_alipuhui20.py`：直接解析原 `font_alipuhui20.c` 的 LVGL fmt_txt 数组子集化（ASCII + 标点 +
  全部 `main/*.c` 非 ASCII 字符 + 常用汉字），无需原始 TTF。
- `tools/gen_bitmap_font_bin.py`：复用 `gen_bitmap_font.py` 的码表与字形生成 `bitmap_font.bin`（约 68.3 KB）。
- `tools/gen_ota_assets.py`：生成双 bank LittleFS 目录与 `manifest_a/b.json`、XAB1 资源 OTA 包
  `assets_bundle-<seq>.bin`，并调用 `littlefs-python` 生成精确 `0x3EE000` 大小的 LittleFS 镜像，随后以
  设备几何参数（block=4096, read/prog=128/128, cache=512, name_max=64）在主机挂载镜像回读全部 30 个文件并核对 SHA-256。
- `tools/ota_keygen.py`：Ed25519 密钥生成/查看，私钥默认存仓库外 `~/.config/xiaoan-ota/manifest_ed25519.pem`
  （0600 权限），绝不写入工程目录。
- `tools/ota_release.py`：按「构建应用 → 可选 Secure Boot `espsecure.py sign_data` 签名 → 对最终 `.bin` 计算
  `size_bytes`/`sha256` → 生成 manifest 原始字节 → Ed25519 对原始字节签 64 字节 `.sig`」顺序生成发布目录。
- `tools/ota_mock_server.py`：参考 `/api/ota/v1/*` HTTP 服务器（chobist LAN 直发语义 + 可选 `--require-token`
  模拟 VPS Token 网关，manifest `Cache-Control: no-store`、固件不可变缓存、SHA-256 ETag、精确 Content-Length、
  禁止跨域跳转）。也可直接用于本机/局域网联测。
- `tools/gen_ota_nvs.py`：用 IDF v6 `nvs_partition_gen.py` 生成 0x6000 字节 NVS 配置镜像（`ota_sec.token`、
  `ota_state.vps_url/pubkey/cur_seq`）。
- `tools/flash_ota_migration.sh`：最后一次 USB 迁移脚本（先自动全片 16 MiB 备份，再擦 otadata 区域，写
  bootloader / 分区表 / 初始 otadata / ota_0+ota_1 双份基线 / LittleFS 镜像，默认不碰 NVS）。

## 2. 新分区表（`partitions.csv`）

```csv
# Name,   Type, SubType, Offset,   Size,     Flags
nvs,      data, nvs,     0x9000,   0x6000,
phy_init, data, phy,     0xF000,   0x1000,
ota_0,    app,  ota_0,   0x10000,  0x600000,
ota_1,    app,  ota_1,   0x610000, 0x600000,
otadata,  data, ota,     0xC10000, 0x2000,
assets,   data, littlefs,0xC12000, 0x3EE000,
```

已用 ESP-IDF v6.0.1 `gen_esp32part.py --flash-size 16MB` 做 CSV→BIN→CSV 校验：无重叠，`assets` 末尾恰为
`0x1000000`；NVS 仍为 `0x9000/24K`、PHY 仍为 `0xF000/4K`；不保留 `factory`。

## 3. 资源布局与瘦身实测

LittleFS 挂载点 `/assets`（镜像根目录即 `/assets`）：

```text
/bank_a/UI_FONT_18.bin, bitmap_font.bin, pet/<group>_<00..03>.p4i
/bank_b/同上
/manifest_a.json, /manifest_b.json      # schema_version=1, asset_abi=1, release_seq, files[{path,size,sha256}]
```

实测数据（`build/ota_assets`）：
- 每 bank 原始资源 + manifest 约 `1,456,045 B`（≈1.39 MiB）；双 bank 合计原始 `2,912,090 B`。
- `littlefs-assets.bin` 精确大小 `4,120,576 B`（`0x3EE000`）；主机挂载回读 30/30 文件 SHA-256 全部一致，
  使用 742 / 1006 个 4 KiB 块（占用约 2.90 MiB，剩余约 1.08 MiB 留给后续资源更新）。
- 字体字库/P4I 不依赖 TF 卡；18 号 binfont 加载后字形与元数据在 RAM/PSRAM；兜底 20 号小字库内嵌应用镜像。
- 瘦身后应用 `build/szpi_hmi_demo.bin` = **2,938,192 B（`0x2CD550`，约 2.80 MiB）**（当前未开 Secure Boot、
  未签安全启动块的产物），6 MiB 槽剩余约 53%（0x332AB0 B），满足 ≤4.5 MiB 门槛且低于设计 3.2～3.7 MB 预估。
  `.map` 确认 `font_alipuhui20.c`、`UI_FONT_18.bin`、P4I 二进制符号、`ui_bitmap_font_data.c` 均已不再链接。
- 注意：这是当前构建配置（`-O2`、未开 Secure Boot 签名块）的实测；若后续开 Secure Boot 签名块或改配置需复测。

## 4. 服务端接口、manifest 与密钥约定

### 端点（chobist 与 VPS 同一发布目录）
- 逻辑 device_id：`xiaoan-<Wi-Fi STA MAC 12 位小写 hex>`。
- 检查 manifest：`GET {base}/api/ota/v1/devices/{device_id}/manifest?channel=stable`
- 签名 sidecar：`GET {base}/api/ota/v1/devices/{device_id}/manifest.sig?channel=stable`
  （注意 `.sig` 在 `?channel` 之前；返回 64 字节原始签名，设备也兼容 128 hex 或 88 字符 base64）。
- 固件/资源包下载：manifest 中的 `urls`（推荐 LAN URL 在前、VPS URL 在后）。
- LAN base 解析：`CONFIG_HMI_OTA_LAN_BASE_URL` → 否则 `http://<HMI_CHOBIST_HOST>:<HMI_HTTP_PORT>`（已配 chobist 时）
  → 否则文档默认 `http://192.168.0.7:5000`。VPS base：`NVS ota_state.vps_url` 或 `CONFIG_HMI_OTA_VPS_BASE_URL`。
- VPS HTTPS 必须等 SNTP 时间同步后才尝试（`wifi_net_time_synced()`），TLS 使用 `crt_bundle_attach` 校验证书链
  与 hostname，关闭自动重定向（`disable_auto_redirect = true`），401/403/302 直接失败不跟随，杜绝跨域 Token 泄漏。
- Token 只放请求头 `Authorization: Bearer <token>`，且仅对 HTTPS 或匹配 VPS base 的 URL 附加；来源为
  `NVS ota_sec.token`（优先）或开发期 `CONFIG_HMI_OTA_VPS_TOKEN`，日志与 URL 均不输出 Token。
- 签名验证：libsodium `crypto_sign_verify_detached` 对**响应原始字节**验 Ed25519，验签通过后才 cJSON 解析。
  公钥来源：`NVS ota_state.pubkey`（64 hex，可平滑换钥覆盖）→ 否则 `CONFIG_HMI_OTA_MANIFEST_PUBKEY`
  （默认公钥对应 `~/.config/xiaoan-ota/manifest_ed25519.pem`；生产发布请自行 `ota_keygen.py` 另生成并替换）。
- 兼容与版本规则：`product=xiaoan-esp32s3`、`hardware_rev=szpi-s3-n16r8`、`partition_layout=ota6m-assets-v1`、
  `asset_abi=1`、`size_bytes ≤ 0x600000`、安全版本不低于 eFuse 与当前 `app_desc.secure_version`、
  资源 ABI 在写固件前检查；`release_seq < cur_seq` 视为无更新/拒绝降级，`== cur_seq` 时哈希运行槽前
  `size_bytes` 字节与 manifest 比对（相同=无更新，不同=发布异常）。

### XAB1 资源包格式（`assets_bundle-<seq>.bin`）
`b"XAB1"` + `u32le(len(manifest_json))` + `manifest_json` + 按 `manifest.files` 数组顺序的
`u32le(data_size) + data`。设备流式下载时同时算外层 SHA-256 与每文件 SHA-256，写入**非活动 bank**，
全部校验通过后再把内嵌原始 manifest JSON 写入 `/assets/manifest_<x>.json.tmp` 并 `rename` 提交；
任一步失败清理该 bank 已写文件，不动当前运行 bank。

## 5. 构建、资源镜像与发布包生成命令

在工程根 `/home/chobytes/worktrees/hd-p0` 执行：

```bash
# 1. 编译固件（必须 exit 0）
bash /home/chobytes/scripts/esp-build-wt.sh /home/chobytes/worktrees/hd-p0

# 2. 准备 littlefs-python 0.15.0 环境（本工作区已建好 .cache/lfs-venv，可复用或按 --lfs-python 指定）
python3 -m venv .cache/lfs-venv
.cache/lfs-venv/bin/pip install littlefs-python==0.15.0

# 3. 生成双 bank LittleFS 镜像与资源 OTA bundle（自动挂载回读 30 个文件验哈希）
python3 tools/gen_ota_assets.py --asset-seq 1

# 4. 首次 OTA 升级包（release_seq 必须大于基线 NVS cur_seq=1；hash 针对最终 bin）
python3 tools/ota_release.py --seq 2 --version 1.0.2 \
    --asset-bundle build/ota_assets/assets_bundle-1.bin --asset-seq 1 \
    --lan-base http://192.168.0.7:5000
# 若发布时配置了 Secure Boot v2，追加 --secure-boot-key /path/to/sb_rsa.pem（签名后再算 size/sha256），
# 并把 --security-version 设为与固件 CONFIG_BOOTLOADER_APP_SECURE_VERSION 一致的值（当前默认 0）。

# 5. 局域网快速联测服务器（在 chobist 或开发机上运行；发布物同步见下）
python3 tools/ota_mock_server.py --release-dir build/ota_release/2 \
    --host 0.0.0.0 --port 5000
# 模拟 VPS Token 网关可加：--require-token '<per-device-token>'
```

chobist 集成：可直接用 chobist 现有 HTTP 服务挂载 `ota_mock_server.py` 的等价路由（读取同一不可变 release
目录，`/manifest` 与 `/manifest.sig` 两条路由都需实现，manifest 响应 `Cache-Control: no-store`，固件
`Content-Type: application/octet-stream` + 准确 `Content-Length` + 不做 gzip）。VPS 在 62161（或实际端口）做
`Authorization: Bearer <token>` 校验后流式反向代理同一目录，不改写 manifest/固件字节；把 `ota_release.py` 的
`--lan-base` / `--vps-base` 设为设备实际可达地址再发布，确保 manifest 内 `urls` 与真实域名一致。

## 6. 从单 app 分区到双 OTA 槽的迁移与首次刷机步骤

现有 10 MiB `factory` 分区覆盖到 `0xA10000`，且 `otadata` 新地址 `0xC10000` 位于旧 factory 数据范围内，
所以必须先做一次完整 USB 迁移，**不能直接 OTA 切换分区表**。

1. **准备**：确认固件与 LittleFS 已生成（上文命令 1、3），冻结候选版本；记录当前硬件批次与配置。
   私钥（manifest Ed25519 私钥、可选 Secure Boot RSA 私钥）离线备份，不入库。
2. **最后一次 USB 刷机**（默认保留 `0x9000` NVS，不丢 Wi-Fi/校准数据；脚本会自动备份 16 MiB 整片 Flash）：
   ```bash
   bash tools/flash_ota_migration.sh /dev/ttyUSB0
   ```
   脚本执行内容等价于：
   - `esptool.py read_flash 0 0x1000000 flash_backup_<时间>.bin`（整片备份，失败可 USB 回刷恢复）
   - `esptool.py erase_region 0xC10000 0x2000`（清除旧 factory 尾部残留的 `otadata` 伪数据；随后写入构建生成的
     干净初始 `build/ota_data_initial.bin`）
   - `write_flash`：`0x0` bootloader、`0x8000` 分区表、`0xC10000` 初始 otadata、`0x10000` 基线 bin（ota_0）、
     `0x610000` 同一基线 bin（ota_1，作为首启异常时的恢复基线）、`0xC12000` LittleFS 双 bank 镜像。
   - 也可使用 `idf.py flash` 后单独补刷 `0xC12000` 的 LittleFS 镜像与另一槽（不推荐单独 `idf.py flash`，因为它不会写双份基线）。
3. **Token / VPS 地址 provisioning（可选，VPS 必需）**：
   - 若需写入 NVS `ota_sec.token` 与 `ota_state.vps_url`，先备份原 NVS（`0x9000`，`0x6000`），用
     `tools/gen_ota_nvs.py` 生成 `build/ota_nvs.bin`，再在迁移脚本第 4 步传入该文件路径。
   - 注意：该脚本生成的 NVS 镜像是**整分区替换**。若设备原有依赖 NVS 持久化的 Wi-Fi 凭据/校准值（而非仅 Kconfig
     默认 SSID），需先把旧 NVS 备份内容合并进去（或用 `nvs_partition_gen.py` 合并 CSV）再写入，避免覆盖用户配置。
4. **首次启动基线**：
   - 初始 `cur_seq` 取 `CONFIG_HMI_OTA_CURRENT_SEQ`（默认 1），所以首个 OTA 发布包请用 `--seq 2`（或更高）。
   - bootloader 选择 `ota_0`，应用把未定义 `otadata` 状态的基线标为 `VALID`，并加载 `bank_a` 资源。
   - 串口核对：`LittleFS mounted: total=...`、`running slot ota_0 -> active asset bank_a`、
     `UI_FONT_18 loaded`、`bitmap fonts loaded from LittleFS`、`ota manager started`。
5. **立即做一次不插 USB 的全空中闭环**（文档 §7.2，未完成前不要把设备视为“免 USB”）：
   - 用 `ota_mock_server.py` 在 chobist LAN 地址提供 `--seq 2` 发布物。
   - 设置页手动检查 → 下载升级 → 立即重启（或先关闭选择稍后重启），确认进入 `ota_1`、槽位交替、
     资源映射切到对应 bank、首启自检通过后串口出现 `self-test PASSED -> marked VALID`。
   - 再发布 `--seq 3` 升回 `ota_0`，并制造一次首启失败（例如临时把自检失败路径打开或损坏备用 bank 的字体文件
     配合测试包）确认回滚到旧槽且旧资源 bank 可读。

## 7. 设备端状态、回滚与安全行为摘要

- 启动时若运行分区为 `ESP_OTA_IMG_PENDING_VERIFY`：进入专门自检任务，不发起任何新 OTA。自检项：NVS 写读、
  LittleFS 已挂载且当前 bank manifest/ABI/15 文件 SHA-256 全过、18 号字体确实从 LittleFS 加载成功（非降级）、
  3 套位图字库加载成功、idle 组 P4I 可读取且头部可解析。全过调用 `esp_ota_mark_app_valid_cancel_rollback()`
  并把 `next_seq` 提升到 `cur_seq`；失败记录原因到 NVS `last_err` 并调用
  `esp_ota_mark_app_invalid_rollback_and_reboot()`。首启 panic/WDT/断电未确认由 bootloader 自动回滚旧槽。
- 正常状态下载前要求当前应用为 `VALID`（或首次 USB 已自动确认的 `UNDEFINED` 基线），`PENDING_VERIFY` 禁止再 OTA。
- 下载顺序：`esp_ota_begin` → 首 512B 校验镜像 magic/chip_id/app_desc magic 与 secure_version → 4 KiB 分块
  `esp_ota_write` + 流式 SHA-256 → 长度精确且不多不少 → `esp_ota_end` → 外部 manifest SHA-256 一致 →
  写目标槽 `otaX_bank` 绑定与 `next_seq` → `esp_ota_set_boot_partition` → 等待用户确认重启。
- 任一失败在切槽前调用 `esp_ota_abort`（若已 begin）与 `esp_http_client_cleanup`，清理半成品 bank 文件，
  恢复原业务，不切启动分区。同一目标槽最多 3 轮整包重试（网络类错误切换 URL / 退避；401/403、哈希、签名、
  硬件/ABI/安全版本不符立即拒绝不重试）。
- 内存门限（待真机校准）：擦写前检查内部 RAM 最大空闲块 ≥ `HMI_OTA_MIN_INTERNAL_KB`（默认 32 KiB）且 PSRAM
  空闲 ≥ `HMI_OTA_MIN_PSRAM_KB`（默认 2 MiB），并在串口打印三项内存实测值。

## 8. 真机验证点清单（对应设计 §11）

1. **构建与容量**：`size` 镜像 ≤4.5 MiB；分区表 `gen_esp32part.py` 复核偏移；LittleFS 双 bank + manifest 容量占用
   与串口 `esp_littlefs_info` total/used 对照；无 TF 卡冷启动字库/P4I/OTA 全正常。
2. **LAN / VPS 升级**：同网 LAN v1→v2 只写另一槽并重启为 VALID；屏蔽 LAN 后仅 VPS（HTTPS + 正确域名 CA +
   Token）成功且文件哈希一致；下载中断 chobist 后换 VPS 从头重下；VPS 错 Token/错 CA/时间未同步被拒绝。
3. **交互**：启动联网仅拉 manifest 与 `.sig`（不擦槽、不自动重启，有更新 Toast）；手动检查 30s 限流；下载完成选
   「关闭」（稍后重启）后目标槽与资源映射不被后续任务覆盖，重启后才进新槽；连续 v1→v2→v3 槽位交替。
4. **异常与断电**：在 0%、1%、25%、50%、95% 与 `esp_ota_end` 前断网/断电，未切槽则仍启动旧版；切槽后首启自检前
   断电/触发 panic/WDT，下一次由 bootloader 回旧版且旧 bank 字体/P4I 可读；改 manifest 一字节、换错 `.sig`、改固件
   一字节、截断、加长、错误 product/layout/ABI/release_seq/security_version 全部拒绝。
5. **自检失败注入**：令目标 bank 某文件哈希不符或 18 号字体缺失并发布测试包，首启自检失败调用 invalid 回滚，
   日志与 NVS `last_err` 有原因。
6. **配置与业务回归**：Wi-Fi、方向校准、设备名、AirPlay 设置、OTA Token 在 v1→v2→回滚 v1 不丢，日志无
   `nvs_flash_erase`（NEW_VERSION_FOUND 分支）；首页/四页/Toast/告警/OTA 面板中文、标点（`% - + ° · › …`）与
   动态设备名无缺字白屏；12 帧 P4I 正常解码（组缓存切换无撕裂）；OTA 前后 AirPlay 发现/连接/起播/暂停/音量/封面
   正常，OTA 期间 AirPlay 与宠物动画停止、无 LittleFS 读写竞争；ALS 自动亮度在 OTA 恢复后继续采样；记录字体
   加载后与 OTA 静默前后内部 RAM/PSRAM 总空闲与最大空闲块并据此校准门限。

## 9. 遗留风险与未包含项（务必在量产前处理）

1. **Secure Boot v2 与 anti-rollback 未默认开启**：当前固件依赖 manifest Ed25519 签名 + 流式 SHA-256 +
   `esp_ota_end` 镜像哈希校验保护传输渠道，但未烧 Secure Boot eFuse 时无法防物理刷机/应用控制后的未授权写入。
   量产需在开发板演练 `espsecure.py` 签名、`CONFIG_SECURE_BOOT` 与 `CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK`、
   `security_version` 递增和私钥离线保管（eFuse 写保护不可逆；保留 ROM 下载恢复通道）。`ota_release.py` 已支持
   `--secure-boot-key` 先签名后算哈希。
2. **服务端与域名待落地**：VPS 实际域名、证书 CA、每设备 Token 发放/吊销/轮换、chobist 的 `/manifest` 与
   `/manifest.sig` 路由需按 §5 在 chobist/VPS 工程配置；本仓库提供等价参考服务器与联测脚本，不含线上部署变更。
3. **Token 与 NVS 安全**：未开启 Flash Encryption 时，物理读取 Flash 可拿到 NVS 中的 VPS Token；若威胁模型包含
   拆机读片，需在最后 USB 窗口一并评估 Flash Encryption / NVS Encryption。`gen_ota_nvs.py` 整分区替换 NVS 的
   注意点见 §6 第 3 步。
4. **业务静默边界**：按约束未修改 `audio_*.c` / `auto_als.c` / `als_*.c` 逻辑——AirPlay 服务被停止并禁止自动拉起、
   PTT 被屏蔽、宠物动画暂停，自动亮度通过公开 `auto_als_notify_screen` 通知暂停；butler HTTP / 米家 MQTT / SNTP
   未强停（靠低带宽与内存门限保护）。若真机实测 OTA 期间出现内存抖动或摄像头残留事务，需在这些模块的公开接口上
   补充显式 stop/wait 后再擦写。默认内部 RAM 最大空闲块门限 32 KiB 偏保守（低于设计建议的 64 KiB），需按真机实测上调。
5. **续传与资源事务细节**：第一版不支持跨重启断点续传，失败后从头重下目标槽。资源 staging 直接把新文件写入
   非活动 bank 目录（会覆盖该非活动 bank 的旧文件）：当前活动 bank 完全不动；若新应用确认有效前回滚，旧应用
   仍用其绑定 bank（不与非活动 bank 冲突）；但若未来某非活动 bank 曾绑定给待升级目标槽，断电残留的部分新文件
   不会被旧应用读到，下次 OTA 会重新清理重写。真正多文件原子切换仍依赖最后的 manifest `.tmp`→`rename` 提交。
6. **同序号哈希比对与签名镜像**：`release_seq == cur_seq` 时对运行分区前 `size_bytes` 字节算 SHA-256；前提是
   该 `.bin` 长度与当初 `esp_ota_write` 写入字节一致（标准 OTA 写入成立）。若 USB 基线用 `esptool` 写入带 Secure Boot
   对齐填充的镜像且 `size_bytes` 口径不同，同序号检查可能报“相同序号哈希不同”而拒绝——同序号包本就不应重复发布。
7. **密钥轮换粒度**：当前固件单公钥生效（NVS `ota_state.pubkey` 可覆盖编译期公钥）；设计中的“双公钥同时内置平滑轮换”
   未做双槽公钥表，换钥流程应先发布带新公钥可信过渡包或在维护窗口更新 NVS 公钥，再切换新私钥签名。
8. **未完成真机验证**：本次实施验证了编译 exit 0、分区表往返工具、LittleFS 镜像主机挂载与 30 文件 SHA-256 回读、
   签名/验签与篡改拒绝、LAN/Token HTTP 下载一致性、XAB1 包解析一致性和 NVS 镜像生成；未连接实体开发板烧录，
   上电后的首启自检时序、内存门限、真实 AirPlay/ALS 互斥需按 §8 在开发板逐项验收后再迁移正式设备。
