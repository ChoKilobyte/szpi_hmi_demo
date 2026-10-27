# szpi_hmi_demo —— 家居智能管家 HMI Demo（立创·实战派 ESP32-S3）

毕业设计「家居智能管家」交互终端的最小可运行 demo：LVGL 五页 UI + 意图总线 + BOOT 键语音流程 + IMU 手势 + ES8311/ES7210 音频，**并作为 AirPlay 2 音箱被 iPhone/Mac 发现投送**。传感器/对话数据仍是假数据，但**网络、时间、投送是真实的**。

- 设计依据：《人机交互界面设计.md》（页面线框 §4、配色 §3.2、意图总线 §2、反馈矩阵 §2.2、实现结构 §7）
- 状态机依据：《系统交互设计方案.md》§3；联网/投送依据 §6（音乐交互）与《ESP32-S3-AirPlay2音箱方案.md》
- 硬件：立创·实战派 ESP32-S3（N16R8，320×240 触摸屏 / ES8311+ES7210 / QMI8658A / BOOT 键）

## 构建与烧录

```bash
# 环境（本机 ESP-IDF v6.0.1；注意 /opt/homebrew/bin 需要有 python3，见下方「坑」）
mkdir -p /tmp/pybin && ln -sf /opt/homebrew/bin/python3.14 /tmp/pybin/python3   # 若已有 python3 可跳过
export PATH="/tmp/pybin:/opt/homebrew/bin:$PATH"
source ~/.espressif/v6.0.1/esp-idf/export.sh

idf.py set-target esp32s3   # 首次（会从组件仓库拉 mdns/libsodium/esp_audio_codec）
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor

# 网络凭据 / 设备名改这里
idf.py menuconfig   # → 家居智能管家 · 网络配置 / AirPlay 2 接收器
```

> **fish shell 用户注意**：上面的 `export`/`export.sh` 是 bash 语法，fish 下会报
> `Unsupported use of '='`。fish 请改用官方 fish 版脚本：
>
> ```fish
> set -gx PATH /tmp/pybin /opt/homebrew/bin $PATH
> source ~/.espressif/v6.0.1/esp-idf/export.fish
> idf.py menuconfig
> ```
>
> 或者先执行 `bash` 进入 bash 再按上面 bash 命令走。另外命令默认你**已在工程目录**
> （`~/end/毕业设计esp32/szpi_hmi_demo`）里，不要再 `cd 毕业设计esp32/szpi_hmi_demo`。

## 分区表（partitions.csv）

| 分区 | 偏移 | 大小 | 说明 |
|---|---|---|---|
| nvs | 0x9000 | 24K | Wi-Fi 凭据 / AirPlay 设备名与 HAP 密钥对 / 音量 |
| phy_init | | 4K | |
| factory | 0x10000 | **10M** | 应用 + 18 号 binfont + 阿里普惠 20 号兜底字库 + AirPlay 协议栈 |

> 加 AirPlay + 18 号字库后固件 8.67MB，10M 分区仍余 17%，**无需改分区表**。

## sdkconfig 关键项（sdkconfig.defaults）

- `CONFIG_ESPTOOLPY_FLASHSIZE_16MB` / `CONFIG_SPIRAM_MODE_OCT` / `CONFIG_SPIRAM_SPEED_80M` / CPU 240MHz
- `CONFIG_PARTITION_TABLE_CUSTOM=y`（用上面的 10M factory）
- `CONFIG_LV_COLOR_16_SWAP=y`、`CONFIG_LV_MEM_CUSTOM=y`
- `CONFIG_LV_INDEV_DEF_READ_PERIOD=15` / `CONFIG_LV_DISP_DEF_REFR_PERIOD=20`（滑页跟手；默认 30/30 太钝）
- `CONFIG_LV_FONT_MONTSERRAT_14/20/24/32/48=y`（数字/英文；48 为主页大时钟）、`CONFIG_LV_FONT_FMT_TXT_LARGE=y`（中文字库用扩展 Unicode 区，必须开）
- `CONFIG_LIBC_NEWLIB=y`（避开中文路径 + picolibc specs 的坑，见「踩坑记录」）
- `CONFIG_LWIP_SNTP_MAX_SERVERS=2`（首选 + 兜底两台 NTP）
- AirPlay 相关：`LWIP_MAX_SOCKETS=16`、`LWIP_SO_RCVBUF=y`、`LWIP_UDP_RECVMBOX_SIZE=64`、`MBEDTLS_DEFAULT_MEM_ALLOC=y`、`SPIRAM_MALLOC_ALWAYSINTERNAL=4096`、`FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y`、`LIBSODIUM_USE_MBEDTLS_SHA=n`

> 注意：`sdkconfig.defaults` 里 **int 型配置项后面不能写行内注释**，Kconfig 会把注释当成取值并告警 `value ... is invalid ... assignment ignored`。

## 组件依赖（main/idf_component.yml）

`lvgl/lvgl ~8.3.0` · `espressif/esp_lvgl_port ~1.4.0` · `espressif/esp_lcd_touch_ft5x06 ~1.0.7` · `espressif/esp_codec_dev ~1.6.2`

## 组件依赖（components/airplay_esp32/idf_component.yml）

`espressif/mdns ^1.11.1` · `espressif/libsodium ^1.0.21` · `espressif/esp_audio_codec ^2.5.0`

> esp_codec_dev 必须用 **1.6+**：1.3.x 的 CMakeLists 只写 `REQUIRES driver`，在 IDF v6（驱动已拆成 esp_driver_gpio/i2c/i2s/spi 独立组件）下找不到 `driver/i2s_std.h` 等头文件；1.6.2 起按 IDF 版本自动切 `esp_driver_*`，且保留 `bus_handle`（新 i2c_master）支持。

## 构建结果

- `build/szpi_hmi_demo.bin`：当前版本 **8,680,784 B（0x847550，约 8.68MB）**；10M factory 分区余 17%
  - 中文资源：`font_alipuhui20.c` 全字库（兜底，目标码约 5.5MB）+ `UI_FONT_18.bin`（主排版，1.18MB）
  - 其余：Wi-Fi/SNTP 约 +0.6MB，AirPlay 协议栈（含 libsodium/mdns/esp_audio_codec）约 +0.55MB
- bootloader 21KB，分区表 3KB

## 网络与 AirPlay

### 一、Wi-Fi 连接（`main/wifi_net.c` + `main/Kconfig.projbuild`）

- station 模式；凭据默认值走 Kconfig（`idf.py menuconfig` → **家居智能管家 · 网络配置 → Wi-Fi 连接**）：
  SSID 默认 `chobits`、密码默认 `chobytes`。凭据写入 NVS 后由 Wi-Fi 驱动持久化，**改过一次后以 NVS 为准**；
  重新烧录不会清除 NVS（需要恢复默认可在 menuconfig 改，或 `idf.py erase-flash` 清空 NVS）。
- **断线自动重连（指数退避）**：初始 1s，每失败一次翻倍，上限 30s（`HMI_WIFI_RECONNECT_MIN_MS/MAX_MS` 可调）。
- 关掉 modem 省电（`esp_wifi_set_ps(WIFI_PS_NONE)`）：AirPlay 音频对抖动敏感，射频不进 DTIM 睡眠。
- 状态变化只投意图，不碰 UI：`INTENT_NET_UP/NET_DOWN` → 路由器 → `UI_EVT_NET_STATE`。
- UI 联动：
  - 状态栏左侧 **Wi-Fi 图标**：**拿到 IP 才变白**，未连接/掉线为灰；
  - **设置页 Wi-Fi 行**显示真实 SSID（在线时文字转绿），掉线显示「未连接（重连中）」；
  - **关于页**显示真实 IP（在线 `已联网 · IP x.x.x.x`，离线 `离线演示 · IP --`）。

### 二、SNTP 时钟同步（`main/wifi_net.c`）

- `esp_sntp` 轮询模式：首选 **ntp.aliyun.com**，兜底 **pool.ntp.org**（Kconfig 可改），时区 `CST-8`
  （`setenv("TZ", ...) + tzset()`，在启动时就设好，对时完成的瞬间 `localtime()` 就是北京时间）。
- 同步成功 → 通知回调投 `INTENT_TIME_SYNCED` → `UI_EVT_TIME_SYNCED` → 主页大时钟、日期行与状态栏时间
  **无缝从「上电自增的假时钟（10:23）」切到真实时间**；未同步时行为与离线版完全一致（UI 无感）。
- 兜底：监控任务每 2s 检查系统时间是否已被别处设好（例如 AirPlay 侧的时间戳同步），是则同样切真实时钟。

### 三、AirPlay 2 接收器（`components/airplay_esp32/`）

移植自 [rbouteiller/airplay-esp32](https://github.com/rbouteiller/airplay-esp32) v0.2.1（AirPlay 2 / HAP 配对 / ALAC+AAC 解码 / PTP 多房间时钟），
按组件方式接入本工程，**裁剪掉**：SPIFFS 配网页（`web_server.c`/`log_stream.c`/`ota.c`/`dns_server.c`）、
蓝牙 A2DP（S3 无经典蓝牙）、W5500 以太网、OLED/SPI 显示屏、板级 `boards` 组件（本板引脚由 BSP 提供）。

#### iPhone 投放步骤

1. 确保开发板与 iPhone 连的是**同一个 2.4GHz Wi-Fi**（本板只连 2.4G）。
2. 开机后串口日志出现 `AirPlay 服务就绪（RTSP :7000 + mDNS 广播）`（在此之前需要先拿到 IP）。
3. iPhone 控制中心 → 点「隔空播放」→ 选择 **ESP32 音箱**（设备名可在 menuconfig 改）。
4. 投送成功：屏幕自动切到**音乐页**、弹 Toast「AirPlay 已连接」、状态底线变**紫**，随后曲名会被 iPhone 发来的元数据覆盖。
5. 停止投送（或断开）：Toast「AirPlay 已断开」并**自动回主页**。

#### 音乐页远程控制（DACP）

音乐页的 ⏮ / ⏯ / ⏭ 与「摇晃下一首」现在统一走意图总线，由 `main.c` 按会话状态分流：

- **AirPlay 会话进行中**（`airplay_esp32_session_active()`）：
  `airplay_esp32_remote_prev/next/play_pause()` → `playback_control_*()` → `dacp_send_prev/next/playpause()`。
  - 只在会话期有效；不会用本地假曲目覆盖手机推来的真实曲名。
  - ⏯ 在 DACP 可用时做一次本地乐观翻转（手机端通常不回 RTSP PLAYING/PAUSED），保证按钮/状态栏立即响应。
  - DACP 不可用（AirPlay 2 客户端未带 DACP-ID/Active-Remote）时：next/prev 会打 warning；
    play/pause 自动退化为 `playback_control` 的本机静音回退，并回发 PLAYING/PAUSED。
- **无会话**：保持原有本地演示。⏭ 切假曲目；⏮ 播放超过 3s 先回本曲开头，否则切上一首；
  ⏯ 翻转本地播放状态。
- 会话结束（`airplay_esp32_stop()` 或 TEARDOWN）后 `s_session_active` 清零，下一次按键自动回到本地演示。

> DACP 是 AirPlay 1 时代的 HTTP 控制通道；AirPlay 2 客户端不一定带 DACP 头。组件在
> `dacp_is_active()` 为假时会明确打日志，不会“假装成功”。

#### 配对码（HAP）

- AirPlay 2 走 **HAP 瞬时配对（transient pairing）**，PIN 固定 **`3939`**（实现在 `hap/hap_pair_setup.c`，
  公钥/密钥对首次开机生成并存 NVS）。
- iOS 一般**不会弹输入框**（瞬时配对免码）；若某些客户端弹了，输入 `3939`。
- 家庭 App 的普通添加（非 transient）同样使用 **`3939`**；若它要求输入设置码，输入 `3939`。

#### 家庭 App 配对（pair-setup M1–M6，本轮修复）

家庭 App 的「添加配件」会走 **非 transient** 的 pair-setup（M5/M6 交换长期密钥），
与 AirPlay 的瞬时配对共用同一套 SRP。本轮定位并修复了三处：

1. **M4 必失败（SRP 密码不一致）**：`srp_start()` 在非 transient 时用 `"0000"` 算 verifier/B，
   而 `srp_verify_client()` 里写死用 `"3939"` 重算 `v`。两边 `x`/`S` 不同，M1 证明永远校验不过。
   现在 `srp_start()` 把 `v` 存进 session，verify 直接复用；PIN 统一为文档里的 `3939`。
2. **证明序列化不符合 HAP**：HAP 的 `K=H(S)`、`M1`、`M2` 都用 **384 字节定长**的 A/B/S 和
   16 字节 salt；旧实现用最小长度并裁掉 salt 前导零，属于间歇性失败源。已按 `fast-srp-hap`
   的定长格式修正。
3. **M5/M6 原来是空实现**：旧 `hap_pair_setup_m5()` 只解密、不校验/不回应，家庭 App 在 M4 之后
   必然停在 M5。现在完整实现：
   - 解密 M5 子 TLV（identifier + Ed25519 LTPK + signature）；
   - 用 `Pair-Setup-Controller-Sign-Salt/Info` 派生 `ControllerX`，校验 iOS 签名；
   - 用配件 Ed25519 长期密钥签 `AccessoryX || accessory_id || AccessoryLTPK`；
   - 按 `PS-Msg06` 加密回 M6。
   配件标识与 pair-verify 一致（Wi-Fi MAC 字符串）。

> **RAM 取舍**：libsodium 的 Ed25519 验签本身要 ~1.5KB 栈，叠加 M5 缓冲会超出 RTSP client
> 原 6KB 栈（实测 `LoadProhibited`）。M5 的大缓冲已改堆分配，并把 `rtsp_client` 栈从 6KB
> 提到 **8KB**；启动时 `4/4` 会话模拟仍通过（服务就绪后 free≈15–17KB）。
>
> **主机侧回归**：`tools/hap_pair_probe.py` 可模拟 M1/M3/M5（Ed25519 + ChaCha20-Poly1305），
> 校验板子返回的 M4/M6 证明；`--flags 0x10` 走瞬时配对，`--flags 0` 走非 transient。
>
> **注意**：本设备是 AirPlay 接收器，不是完整的 HomeKit 配件（没有 `/accessories` 数据库）。
> 主机侧 M1–M6 已验证通过；家庭 App 实机添加如果还停在后续步骤，需要看它是否在请求
> HomeKit 配件数据库，而不是配对本身。

#### 引脚（与 BSP 一致）

| 信号 | GPIO | Kconfig |
|---|---|---|
| MCLK | **38** | `AirPlay 2 接收器 → I2S 引脚 → I2S MCLK GPIO` |
| BCK  | **14** | `... I2S BCK GPIO` |
| WS/LRCK | **13** | `... I2S WS/LRCK GPIO` |
| DOUT | **45** | `... I2S DOUT GPIO` |
| DIN（麦克风，AirPlay 不用） | 12 | 由 BSP 的 ES7210 使用 |

> 上游默认是 MCLK=8 / BCK=11 / LCK=13 / DIN=12；本工程已在 `Kconfig.projbuild` 里改成上表，
> 且**实际不生效于 I2S 初始化**——真正的 I2S 通道由 BSP 创建（见下节），这几个宏只影响 `audio_output.c` 的编译期常量。

#### I2S 仲裁方案（最大集成难点，务必先读）

硬件事实：本板 ES8311（播放）与 ES7210（录音）**共用 I2S1 的 MCLK/BCK/WS**，BSP 在 I2S1 上建了一对
**全双工 TX/RX**；ESP-IDF 里**同一 I2S 端口只能存在一个 TX channel**，而 AirPlay 也要往同一个 ES8311 写 PCM。
采用的方案是「**TX 句柄唯一归属 BSP + 采样率在会话边界切换 + 提示音闪避**」：

1. **句柄归属**：AirPlay 侧 `audio_output.c` **不再自建 I2S 通道**，改为通过 `airplay_config_t.i2s_tx_handle`
   借用 BSP 的 `i2s_chan_handle_t`（`bsp_i2s_get_tx_handle()`）；DMA 参数与 BSP 的 `I2S_CHANNEL_DEFAULT_CONFIG`
   对齐（6 描述符 × 240 帧），上游时序引擎按这两个数算管线延迟，所以用 `AIRPLAY_I2S_DMA_*` 宏统一。
2. **采样率切换**：本机提示音是 16kHz，AirPlay 原生 44.1kHz。
   - 会话开始（首个 RTSP `PLAY`/`RECORD` 事件）：`audio_out_airplay_begin()` → 先**关闭录音口**
     （全双工对共享 BCK/WS，不关麦克风会被一起带跑，而且 esp_codec_dev 会以「两侧采样率冲突」拒绝切时钟）
     → `bsp_codec_set_out_fs(44100)`（关再开播放口，ES8311 与 I2S TX 一起重配）→ 开功放 PA；
   - 会话结束（`TEARDOWN`/断开）：`audio_out_airplay_end()` → 切回 16kHz → 重开麦克风 → 恢复本机音量 → 关 PA。
3. **提示音闪避**：`tone_gen` 不再直接写 I2S，改走 `audio_out_write_tone()`；AirPlay 会话期间该函数直接返回
   错误，提示音**丢弃不混音**（`s_airplay_active` 标志 + 互斥锁保证切换与写入不交叉）。
4. **播放任务生命周期**：AirPlay 的播放任务只在会话期间运行（`audio_output_start/stop` 挂在会话边界），
   空闲时它不会往 DMA 里灌静音，本机提示音因此独占输出。
5. **ES7210 的 RX 通道不动**：AirPlay 不碰录音链路，只在会话期间把它关掉；`bsp_get_feed_data()` 在录音口
   关闭时返回错误，麦克风 RMS 任务已加错误退让，不会空转。

> 备选方案（未采用）：会话前 `i2s_del_channel` 释放 BSP TX、结束后重建 + 引用计数。选当前方案的理由是
> 通道始终只有一个拥有者、没有「释放/重建」窗口，且 esp_codec_dev 的 I2S 重配逻辑（disable→reconfig
> slot/clock→enable，并识别全双工对）已被本工程验证可用。

#### 事件接入意图总线

`components/airplay_esp32/src/airplay_esp32.c` 订阅上游的 `rtsp_events` 观察者，转成回调 → `main.c` 转成意图：

| AirPlay/RTSP 事件 | 回调 | 意图 | UI/硬件行为 |
|---|---|---|---|
| 客户端接入 / `PLAYING` / **收到首个音频包**（三路任一） | `AIRPLAY_EVT_SESSION_BEGIN` | `INTENT_AIRPLAY_BEGIN` | 音乐页 + Toast「AirPlay 已连接」+ 状态色变紫 + 音量归属 AirPlay |
| `TEARDOWN`/连接断开/60s 无音频 | `AIRPLAY_EVT_SESSION_END` | `INTENT_AIRPLAY_END` | Toast「AirPlay 已断开」+ **回主页** + 恢复本机音量 |
| 恢复播放 / 暂停 | `PLAYING`/`PAUSED` | `INTENT_AIRPLAY_PLAYING` | 播放/暂停图标与进度条走/停 |
| `SET_PARAMETER volume` | （会话进行中每 500ms 轮询 `airplay_get_volume_q15()`） | `INTENT_AIRPLAY_VOLUME` | 状态栏/音乐页/设置页三处音量同步 |
| 元数据（曲名/艺术家） | `AIRPLAY_EVT_METADATA` | `INTENT_AIRPLAY_META` | 音乐页曲名覆盖假曲目 |
| `progress:` 头 / text 参数 / bplist 的 `elapsed`+`duration` | `AIRPLAY_EVT_PROGRESS`（value=位置, value2=时长） | `INTENT_AIRPLAY_PROGRESS` | 音乐页进度条**真实位置/时长校正** |
| `SET_PARAMETER` 的 `image/jpeg` body | `AIRPLAY_EVT_ARTWORK`（value=字节数, value2=版本） | 直接投封面队列（不占意图总线） | 解码后替换音乐页封面 |

**会话触发为什么要三路**：AirPlay 2 的播放流程里 `PLAYING` 事件并非每个发送端都会发（有的只走
`SETUP` + 事件通道 + 缓冲 TCP）。只绑 `PLAYING` 会出现「元数据能到、但采样率没切、播放任务没启动」
的假连接。现在 `CLIENT_CONNECTED` / `PLAYING` / **看门狗发现 `packets_received` 增长** 任一都会开会话；
同时播放任务在服务启动时就常驻创建（空闲不写 DMA），彻底消除这一时序依赖。

音量约定：**远端音量只更新本机「音量单一数据源」与 UI**，实际衰减由 AirPlay 侧软件增益完成；
会话结束后把该值写回 ES8311，保证 UI 与硬件一致（否则会出现二次衰减）。

#### 播放进度（真实位置/时长）

- 组件把 `position_secs`/`duration_secs` 随 `AIRPLAY_EVT_PROGRESS` 上报；
- 音乐页 `ui_page_music_set_progress(pos, dur)` 校正 `s_progress`/`s_track_len` 与进度条量程；
- 两次事件之间，LVGL 的 1s 定时器本地 +1s 插值（`progress_timer_cb`），收到新事件即校正；
- 暂停时 `INTENT_AIRPLAY_PLAYING(0)` 让 `s_playing=false`，插值停止；恢复后继续；
- 会话结束不再自动「下一首」，曲名/封面按会话清理（本地演示模式仍保留原假曲目逻辑）。

#### 专辑封面

1. `CONFIG_ENABLE_AIRPLAY_ARTWORK=y`（默认开）→ mDNS 的 `md` 记录变成 `0,1,2`，iPhone 才会投封面；
2. `rtsp_handlers.c` 在 `image/jpeg` 的 SET_PARAMETER 里把原始字节挂到 `rtsp_metadata_t.artwork_data/len`；
3. 组件 `artwork.c` 同步复制到 **PSRAM**（32KB 粒度扩容，上限 1.5MB），并发 `AIRPLAY_EVT_ARTWORK`；
4. `main.c` 的 `ap_art` 任务：按 1:1 → 1/2 → 1/4 → 1/8 选第一个 ≤128px 的档位，
   用 `esp_jpeg_decode()` 解成 **RGB565 + `swap_color_bytes=1`**（对齐 `CONFIG_LV_COLOR_16_SWAP=y`）；
5. 生成 `lv_img_dsc_t` 投给 LVGL 任务，音乐页把它贴到原 ♪ 占位处（56×56 卡片，`lv_img_set_zoom` 适配，
   小图最多放大 2×）；无封面时保持原 ♪ 占位；会话结束清空。

> 封面解码在独立任务（`ap_art`，优先级 3）里做，LVGL 任务只做 `lv_img_set_src`，守住单线程纪律。
> 旧 `lv_img_dsc_t` 在新图接管时释放，避免每切一首泄漏一份 RGB565 缓冲。

#### 资源占用

- AirPlay 的**抖动缓冲/解密缓冲都在 PSRAM**（`heap_caps_malloc(..., MALLOC_CAP_SPIRAM)`），与 LVGL 共存无冲突；
- `SPIRAM_MALLOC_ALWAYSINTERNAL=4096` 让 >4KB 的分配（含 LVGL 绘制缓冲）落到 8MB Octal PSRAM，
  内部 DRAM 留给 Wi-Fi/AirPlay 的 DMA 描述符与任务栈。

#### 上游代码相对 IDF v6 的移植改动（要点）

本机 ESP-IDF 是 **v6.0.1**，其 mbedTLS 已是 **4.x（TF-PSA-Crypto）**，删除了若干公共头，且上游面向 IDF 5.5：

1. `audio_crypto.c`（AirPlay 1 的 AES-128-CBC 解密）与 `hap_pair_verify.c`（配对签名 AES-128-CTR）：
   改用 **PSA Crypto**（`psa_cipher_*`）。之所以不能用 `mbedtls/aes.h`——本芯片开了硬件 AES 加速
   （`CONFIG_MBEDTLS_HARDWARE_AES=y`），IDF 的 `esp_config.h` 会主动 `#undef MBEDTLS_AES_C`，应用层拿不到低层 AES API。
2. `rtsp_rsa.c`（AirPlay 1 的 Apple-Challenge 签名 / `rsaaeskey` 解密）：去掉 `mbedtls/pk`+`ctr_drbg`+`entropy`，
   直接用 `mbedtls_rsa_context` + `mbedtls_rsa_parse_key()`（PEM→DER 后解析）。PKCS#1 v1.5 无摘要签名与
   OAEP-SHA1 解密都不需要随机数，因此不再需要 DRBG。（该文件的 RSA 低层 API 在 mbedTLS 4 里被挪到
   `mbedtls/private/rsa.h`——`CONFIG_MBEDTLS_RSA_C=y` 时可用，实现仍在库中。）
3. 补了 4 个垫片（`components/airplay_esp32/src/shims/`）替代被裁剪的上游模块：
   `led.c`（无灯带→空实现）、`buttons.c`（无外接按键→空实现）、`wifi.c`（**只读查询**，Wi-Fi 生命周期归 `wifi_net.c`，
   避免两套 Wi-Fi 栈）、`a2dp_sink.h`（蓝牙 A2DP→空实现）。
4. 设备名默认值由 `settings.h` 改读 Kconfig（`CONFIG_AIRPLAY_DEVICE_NAME`，默认「ESP32 音箱」）。

### 四、验证日志摘要

**编译期验证（本机已完成）**

- `idf.py build` 通过：`szpi_hmi_demo.bin binary size 0x708700 bytes`（7,375,104 B），
  `Smallest app partition is 0xa00000 bytes. 0x302600 bytes (30%) free.`
- 组件源码 0 error；`sdkconfig.defaults` 的行内注释告警已修。

**上板验证（`/dev/cu.usbmodem114301`，20s 启动日志，2026-10-23）**

```
I (1804) app_init: Project name:     szpi_hmi_demo
I (2477) wifi_net: Wi-Fi station 启动：SSID 'Rem_c'（凭据持久化于 NVS）
I (2507) audio_out: 自检开始：模拟 AirPlay 会话的采样率切换顺序
I (2517) audio_out: 自检[1/4] 关录音口 (ES7210): ESP_OK
I (2617) audio_out: 自检[2/4] 播放口切 44.1k (ES8311): ESP_OK
I (2677) audio_out: 自检[3/4] 播放口切回 16k: ESP_OK
I (2757) audio_out: 自检[4/4] 重开录音口: ESP_OK
I (2757) audio_out: 自检结论：44.1kHz 切换正常（codec/I2S 路径可用）
I (3657) wifi_net: 拿到 IP：192.168.0.4（SSID 'Rem_c'，RSSI -41 dBm）
I (3677) audio_output: borrowed BSP I2S TX: Rate=44100, DMA_Desc=6, DMA_Frame=240
I (3687) audio_output: playback task created (idle until session begins)
I (3697) mdns_airplay: mDNS hostname: ESP32.local (device name: ESP32 音箱)
I (3707) rtsp_server: RTSP server listening on port 7000
I (3707) airplay: AirPlay 服务就绪（RTSP :7000 + mDNS 广播）
I (4307) wifi_net: SNTP 对时成功 → hmi_demo: clock switched to real time
```

- 无 `Guru Meditation` / 重启循环；启动约 3.7s 完成。
- **mDNS 已用局域网另一台 Mac 验证**：`dns-sd -B _airplay._tcp local.` 能看到实例名
  `ESP32 音箱`（与 Mac 自己的 AirPlay 服务并列出现），说明广播与设备名都正确。

**推流验证（需 iPhone，待现场抓取）**：推流时串口每秒应出现一行
`airplay: diag: codec=... sr=44100 stream=103 buf=N anchor=1 playout=1 ptp=..` 与
`audio_output: play1s: frames=.. bytes=.. zero=.. werr=0 .. rx=.. dec=.. drop=..`，
可据此判断卡在哪一段（详见下节「排查 AirPlay 无声」）。

#### 排查「AirPlay 无声」的日志对照表

| 现象 | 判读 |
|---|---|
| 无 `会话触发(...)` | 发送端没进播放流程（看 `rtsp_server`/`rtsp_handlers` 日志） |
| **没有任何 `SETUP: has_streams=1`** | **客户端没有建立音频流**：`GET /info` 响应不可解析，或 `audioFormats` 里没有它要的流类型。看 `RTSP> GET /info` 后是否打印 `/info: bplist N bytes`，以及客户端在 `SETUP` 前的报文 |
| `SETUP: has_streams=1` 但响应里没有 `dataPort` | stream SETUP 解析/分支异常（看 `SETUP: Stream setup, stream_type=`） |
| 有会话，但 `rx=0` 一直不变 | 音频没到：`dataPort` 没被连接（缓冲流）/ UDP 包没到（实时流）；也可用主机 `nc` 试连 `dataPort` 验证监听 |
| `rx` 增长但 `dec=0`、`drop` 增长 | 解码/解密失败（看 `audio_dec` 的 "AAC decode error"/`decrypt_errors`） |
| `buf` 有值但 `play1s: frames=0` 且 `zero` 增长 | `playing=false` 或 `audio_timing_read` 在等锚点/门控丢帧 |
| `play1s: frames>0` 但 `werr>0` | I2S 写失败（通道被关/句柄无效），看 `last_err` |
| `play1s: frames>0, werr=0` 且仍无声 | codec/功放侧（PA、ES8311 寄存器、音量链路） |

### 五、音频数据通道（本次修复的断点）

**AirPlay 2 正常流程**（端口都在 RTSP :7000 上协商）：

```
GET /info (RTSP)                → 能力：features / audioFormats / audioLatencies / statusFlags
SETUP  (无 streams)             → 分配 eventPort，响应 {eventPort, timingPort}
SETUP  (streams:[{type,ct,spf,sr,shk,eiv}])
                                → 分配音频端口，响应 {streams:[{type,dataPort,controlPort,audioBufferSize}]}
RECORD                          → 开始播放
音频数据：type 96 = 实时 RTP/UDP（发送端往 dataPort 打 UDP）
          type 103 = 缓冲 TCP（发送端主动连 dataPort 的 TCP 监听）
```

**断点**：iPhone/Mac 只发了 initial SETUP 和 RECORD，**始终没有发带 streams 的 SETUP**，
所以客户端永远不知道音频端口 → `rx=0`。根因有两个，都在 `/info` 响应里：

1. **bplist `/info` 对中文设备名无效**：`bplist_write_ascii_string()` 用 ASCII 标记（0x5X）写
   `name`，而默认设备名是「ESP32 音箱」（UTF-8 中文）→ 生成的 bplist 不是合法 plist，
   客户端解析失败 → 拿不到任何能力字段 → 不建立音频流。
   修复：新增 `bplist_write_utf8_string()`——纯 ASCII 仍用 0x5X，含非 ASCII 时按 bplist 规范
   转 **UTF-16BE**（0x6X，含代理对）。
2. **`audioFormats` 只声明了 96**：`audioLatencies` 里有 96/103，但格式数组只有 96，
   macOS 音乐首选 **103（缓冲 TCP）** 时找不到可用格式。修复：两种 `/info`（bplist 与 XML）
   都补上 `{type:103, audioInputFormats:0x01000000, audioOutputFormats:0x01000000}`。

**验证方法（不需要 iPhone）**：

```bash
# 1) 看板子 /info 是否可解析（应打印 name/audioFormats 96+103）
printf 'GET /info RTSP/1.0\r\nCSeq: 1\r\nContent-Length: 0\r\n\r\n' | nc -w 3 <板子IP> 7000

# 2) 模拟完整会话：initial SETUP → stream SETUP(103) → RECORD → 连 dataPort
python3 /tmp/rtsp_probe.py      # 脚本见本次提交记录；也可手写
```
实测（Mac 侧）：`SETUP(103)` 返回 `dataPort=6xxxx`，TCP 连上该端口成功，板子日志
`has_streams=1 → stream_type=103 → Buffered start → RECORD → 断开后回到 16kHz`，0 错误。

**新增的排查日志**：

```
RTSP> SETUP rtsp://… RTSP/1.0 ctype='application/x-apple-binary-plist' body=118
SETUP: has_streams=1, stream_count=1, body=118, ctype='application/x-apple-binary-plist'
SETUP: Stream setup, stream_type=103
/info: bplist 549 bytes（audioFormats 96+103, name='ESP32 音箱'）
```
若出现 `SETUP: bplist body 存在但解析不到 streams` 或 `RECORD 之前没有收到带 streams 的 SETUP`
说明客户端侧仍有问题，按提示检查 `/info` 能力字段。

## 任务绑核与 UI 卡顿（ESP32-S3 双核）

### 拓扑（整改后）

| 核 | 任务 | 优先级 | 说明 |
|---|---|---|---|
| **Core 0（UI 核）** | `LVGL task` | **5**（原 4，且无绑核） | 绑核 + 提优先级；栈 6144（原 4096） |
| | `gesture_task` | 3 | 100ms 读一次 IMU，只投意图 |
| | `boot_task` | 6 | BOOT 键消抖，只投意图 |
| | `net_mon` | 4 | Wi-Fi 状态巡检（2s） |
| | `main`（app_main） | 1 | 意图路由器，默认就在 core 0 |
| **Core 1（音频核）** | `audio_play` | **9** | AirPlay 播放；必须高于所有音频源任务 |
| | `audio_recv` / `ctrl_recv` | 8 / 7 | UDP 收包 / 控制包（上游原本已绑 core 1） |
| | `rtsp_server` / `rtsp_client` | 5 | RTSP 控制（client 栈 **8K**，给 M5 Ed25519 验签） |
| | `event_port` | 5 | AirPlay 2 事件通道 |
| | `buff_audio` | 5 | **TCP 收包 + ALAC/AAC 解码（原先自由核，是抢 UI 的元凶）** |
| | `airplay_sess` | 5 | 会话边界切采样率 |
| | `tone_task` | 5 | 提示音（与 AirPlay 共用 I2S TX） |
| | `airplay_mon` / `dacp_wk` / `airplay_svc` | 4 | 诊断 / DACP / 起服务 |
| | `ap_vol` | 3 | 远端音量轮询 |
| | `ap_art` | **2** | JPEG 封面解码（几十~几百 ms，必须最低） |
| | `mic_rms` | 5 | 聆听期麦克风 RMS |
| | `ntp_clock` | 5 | AirPlay 1 时间同步 |

Wi-Fi/lwIP/系统任务维持 IDF 默认（Wi-Fi 驱动任务 prio 23、core 0）。

改动点：`main/esp32_s3_szp.c`（LVGL 配置）、`main/main.c`、`main/tone_gen.c`、`main/gesture.c`、
`main/wifi_net.c`、`components/airplay_esp32/src/airplay_esp32.c`、
`.../src/audio/audio_output.c`、`.../src/audio/audio_stream_buffered.c`、
`.../src/rtsp/rtsp_server.c`、`.../src/rtsp/rtsp_handlers.c`、`.../src/network/ntp_clock.c`、`.../src/dacp_client.c`。
新建 `.../src/airplay_tasks.h` 统一 `AIRPLAY_UI_CORE/AIRPLAY_AUDIO_CORE`。
每个任务创建处都会打印 `tasks: xxx: core=N prio=M`，启动日志可直接核对。

### 卡死的真实根因（已复现并修复）

不是单纯的"核太忙"，而是 **LVGL 画缓冲放在 PSRAM 导致 SPI DMA 传输失败**：

1. 原配置 `buff_spiram = true`（`buff_dma = false`）→ LVGL 画缓冲在 PSRAM，LCD 的 SPI DMA 直接从 PSRAM 取数；
2. AirPlay 抖动缓冲/解密/解码/封面都是 PSRAM 流量大户，一旦把总线压住，SPI 就报
   `spi_master: DMA TX underflow detected` → `panel_io_spi_tx_param: recycle spi transactions failed`
   → `panel_st7789_draw_bitmap: io tx param failed`；
3. 传输失败后 ESP-IDF **不会再调用 `on_color_trans_done`**，而 esp_lvgl_port 的 `lv_disp_flush_ready()`
   正是在这个回调里；LVGL 于是一直等这块缓冲「送完」，**在 LVGL 任务里 100% 空转**；
4. 结果：Core 0 的 IDLE0 被饿死 → `task_wdt: CPU 0: LVGL task` 每 5s 告警，UI 完全无响应
   （连 app_main 的意图路由都跑不到，AirPlay 服务也起不来）。

**修法**：画缓冲改为**内部 DMA 内存**（`.buff_dma = true, .buff_spiram = false`），
12 行 × 320 × 2B × 2 缓冲 = **15.4KB**；并开**双缓冲**让"送屏"和"渲染"重叠。
（最初是 30 行×2=38.4KB，后来为给 AirPlay 接收任务腾内部 RAM 缩到 12 行，见「内部 RAM 预算」。）
内部 RAM 直连 DMA，不再与 PSRAM 流量争带宽，`DMA TX underflow` 消失。
开机后内部堆剩余约 **167KB**（最大块 128KB），余量充足。

### 内置诊断

- `ui: LVGL stall: N ms (queue=…)`：LVGL 任务两次 20ms 定时器回调之间的间隔超过 300ms 就告警
  —— 下次再出现"卡死"，这行会直接给出停顿毫秒数；
- 每 10s 一行 `ui: LVGL health: stack HWM=… bytes, max gap=… ms`：LVGL 任务栈高水位与最大停顿；
- 各任务创建时打印 `tasks: <name>: core=N prio=M`。

### 本次实测结果（/dev/cu.usbmodem114301）

- 启动：`LVGL task pinned to core 0 (prio 5, stack 6144)`；
  `LVGL draw buffers: 12 lines x 320 px, double-buffered, internal DMA RAM`；
  `internal heap after LVGL buffers: 200287 B free`；
- 空闲 35s：`spi_master` / `io tx param` / `task_wdt` / `Guru` 均为 **0**；
  `LVGL health: stack HWM≈2692 words`（稳定）。本轮同时观察到偶发 500ms gap，
  但它不是 SPI 错误/WDT，详见下面「本轮上板实测」；
- **整页切换压力测试**（临时任务每 400ms 切一页，连续 60 次 ≈ 24s，等价于连续滑屏）：
  同样 **0 次 SPI 错误、0 次 stall、0 次 WDT**，期间 `max gap=58/53/51 ms`（12 行画缓冲下
  整页重绘的物理上限；属 SPI 送屏 + 渲染串行，不是卡死）。压测末尾还会各跑一次
  「首页下拉→末页 / 末页上推→首页」的循环回归，日志见 `ui_pages: wrap ...`。
  压力测试代码保留在 `main.c` 的 `HMI_UI_STRESS` 开关里（默认 0），改 1 可复跑回归。
  > 注：第一次跑压力测试时给测试任务只开了 2048B 栈，收尾打日志时栈溢出重启了一次；
  > 这是测试任务本身的问题，产品任务栈均 ≥3072B，已把该测试任务栈改为 4096B。

## 滑页链路、撕裂排查与纵向循环（本轮）

### 送屏链路审计（结论：不是双缓冲混叠，也不是事务池耗尽）

| 检查点 | 事实 |
|---|---|
| SPI | SPI3，80MHz，`max_transfer_sz = 320×240×2 = 153600 B` |
| LVGL 画缓冲 | **12 行 × 320 × 2B × 2 = 15.4KB，内部 DMA，双缓冲**（未改） |
| 单次 flush | 320×12×2 = **7680 B**，小于 `max_transfer_sz` → **只产生 1 个 SPI 事务**，不会 chunk |
| 事务池 | `trans_queue_depth` 10 → **20**（给双缓冲 + 整页连续重绘留余量） |
| 完成回调 | IDF `esp_lcd_panel_io_spi.c` 只在最后一个 chunk 置 `en_trans_done_cb`；`lv_disp_flush_ready()` **每次 flush 恰好一次**，buffer A 不会在 DMA 完成前被 LVGL 重用 |
| 压测日志 | 60 次切页 + 2 次循环，**0 次** `recycle spi transactions failed` / `io tx param failed` / `DMA TX underflow` |

因此之前日志里的 `recycle spi transactions failed` 属于 PSRAM 画缓冲时代的 DMA 失败（已由
`buff_dma=true, buff_spiram=false` 修掉），当前 12 行内部分块送屏不会再触发。

**残留撕裂的根因判断**：ST7789 在 `swap_xy` 横屏下是**按逻辑列扫描**的（逻辑 x 从 0→319，
每列内逻辑 y 从 0→239）。LVGL 一次 flush 是 320×12 的整行带；在这 0.77ms 的写入期间，
面板扫描已经推进了若干列，新旧像素的分界在不同列上落在不同 y，于是形成**阶梯/斜向缝**。
这不是 A/B 缓冲混叠——混叠会表现为整块错位或花屏，而不是一条随滑动移动的缝。
没有 TE 信号时无法彻底消除；本轮能做的是：
- 保持每个 12 行带一次完整事务、完成回调严格一次，避免额外的二次撕裂；
- 把页面改为**纵向**滚动，让缝与运动方向的关系从“横向滑动 + 阶梯缝”变成“纵向滑动 + 阶梯缝”，
  观感上不再像被斜着切开（最终仍以实屏为准）；
- 若实屏仍有明显撕裂，下一步只能从硬件侧解决（引出 TE 做消隐同步），或在 RAM 允许时改全帧缓冲；
  当前为保 AirPlay `audio_recv` 的 12KB 连续内部 RAM，**不采用全帧缓冲**。

### 跟手性调整

- `CONFIG_LV_INDEV_DEF_READ_PERIOD` 30 → **15ms**：FT5x06 的触摸采样延迟减半；
- `CONFIG_LV_DISP_DEF_REFR_PERIOD` 30 → **20ms**：拖动位置更早进入渲染；
- 仍保留 scroll-snap + `LV_INDEV_DEF_SCROLL_THROW=10`（松手后按速度吸附到相邻页），
  不改成“松手即停”，否则短滑需要拖过半页才能翻页；
- 12 行缓冲下整页重绘的物理上限仍在（压力测试 `max gap 51–58ms`），
  这是 SPI 送屏 + 渲染串行的结果，不是任务被饿死。

### 纵向循环实现（`main/ui_pages.c`）

- 五页改为 `y = i×192`，容器 `LV_DIR_VER`，`snap_y = START`，页点仍横排在底部。
- 循环判定放在 `LV_EVENT_SCROLL_END`：LVGL 的弹性滚动允许越界，读 `scroll_y`
  - 首页 `scroll_y ≤ -12`（继续下拉）→ 末页；
  - 末页 `scroll_y ≥ 768+12`（继续上推）→ 首页。
- wrap 不做 768px 全屏扫屏（12 行缓冲下会非常卡）：
  1. 临时把目标页搬到相邻槽位（首页→末页：末页 `y=-192`；末页→首页：首页 `y=960`）；
  2. `lv_obj_scroll_by()` 只滑**一页高度**（400ms 内，LVGL 的动画上限）；
  3. 动画结束恢复到正常页位，同时把 `scroll_y` 直接落到 768/0。
  实测日志 `moved page screen y 24 -> 24`，收尾前后目标页屏幕坐标一致，**无跳变**。
- `ui_pages_goto()`（状态栏/压测跳页）会先恢复 wrap 期间的临时页位，再按目标页定位；
  压测 60 次切页已按纵向路径重跑。

### Toast：硬性 2s 自消（`main/ui_toast.c`）

- **根因**：旧代码 `lv_timer_set_repeat_count(s_hide_timer, 1)`；LVGL 8.3 在定时器触发一次后
  会把它**从链表删除并 free**，`s_hide_timer` 变成悬空指针，之后的 `lv_timer_reset/resume`
  全是未定义行为 → Toast 永不隐藏。
- **修法**：定时器常驻、不设 repeat_count；到 2s 在回调里 `lv_timer_pause()` 再淡出。
  - 从隐藏/淡出中来的新提示：取消旧淡出、重置透明度、开启新一轮 2s；
  - 显示期间来的任何事件（包括同类 PLAYING/PAUSED 重复事件）：只换文案，**不续期**；
  - 同文案且正在显示：直接忽略；
  - 只有一个 toast 对象，天然不叠加。
- 实测：`toast: show "已联网" (new 2000 ms)` 在 5734ms，`auto-hide` 在 7744ms，误差 0ms。

## 内部 RAM 预算（为什么画缓冲/任务栈要这么配）

AirPlay 的音频接收任务 `audio_recv` 需要 **12KB 连续内部 RAM**（任务栈必须内部）。
真机曾出现：AM 连接、SETUP/RECORD 都成功，但
`Failed to create receiver task` → AM 报「无法选取 AirPlay 装置」——当时内部 RAM 只剩 **7.6KB**。
根因是上一轮把 LVGL 画缓冲从 PSRAM 挪进内部 RAM 救了滑屏，却没给它留够预算。

### 实测余量表（`/dev/cu.usbmodem114301`，两次重启一致）

| 节点 | free internal | 最大块 | 说明 |
|---|---|---|---|
| Wi-Fi 启动前 | 162.7 KB | 120 KB | BSP + LVGL（含 15.4KB 画缓冲）+ UI |
| Wi-Fi 初始化+连接后 | 99.4 KB | 56 KB | 驱动/lwIP（缓冲已尽量落 PSRAM） |
| AirPlay 服务就绪 | 51.4 KB | 31 KB | PTP/HAP/接收/播放任务/mDNS/RTSP |
| **会话模拟（同时建 6K+3K+12K+3K 四个任务）** | **25.4 KB** | **16.4 KB** | 4/4 建成，目标 20KB/8KB 达成 |

启动日志里每次都会打印这组数（`[mem] …` 与 `会话模拟 … 4/4 建成`），
`airplay_esp32_log_headroom()` 会**真的创建 4 个同尺寸任务再删除**，直接预演 AM 连接时的分配。
本轮新增 `[mem] ui built:` 一行，用于观察 binfont 加载 + 建页后的内部 RAM/PSRAM 余量。

> **字体改动后的 RAM 复核**：18 号 binfont 的字形位图（约 1.14MB）与 glyph 描述（约 121KB）走
> PSRAM；内部 RAM 的 cmap/kern 元数据（原生分配约 **9KB**）加载后迁到 PSRAM，净增约 **0.2KB**。上表是加入字库前
> 的实测，接板后应重跑一次启动日志，确认 `[mem] ui built`、`服务就绪` 与 `4/4 建成` 仍达标。

### 释放清单（相对"只剩 7.6KB"的原始状态）

| 措施 | 释放（约） |
|---|---|
| `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y`：Wi-Fi/LWIP 缓冲优先落 PSRAM | +6.7 KB |
| `CONFIG_MDNS_TASK_CREATE_FROM_SPIRAM` + `MDNS_MEMORY_ALLOC_SPIRAM`：mDNS 任务/分配落 PSRAM | +6.0 KB |
| Wi-Fi 收发缓冲 10/32/32 → 6/16/16 | +6.7 KB |
| LVGL 画缓冲 20 行×2（25.6KB）→ 12 行×2（15.4KB），**仍是内部 DMA + 双缓冲** | +10.2 KB |
| 任务栈收敛：`rtsp_client` **保持 8K**（M5 Ed25519 验签需要；曾缩到 6K 会 `LoadProhibited`），`audio_ctrl` 4K→3K、`ap_art` 6K→3.5K、`dacp` 4K→3K、`server/event` 3K→2.5K，以及 `airplay_svc/mon/sess`、`tone`、`gesture`、`boot`、`net_mon` 3~4K→2.5K | +7~9 KB |

> 附带修复：`i2s_channel_disable: the channel has not been enabled yet` 刷屏——来源是
> esp_codec_dev 的 open 路径对刚被 close 的通道再 disable 一次（组件内部），现在只在
> 我们自己的重配窗口里临时静音该 tag（`i2s_disable_log_quiet()`），窗口外保持正常报错。
> 另给 ES8311 切采样率加了 1 次重试，覆盖偶发的 `I2C_If: Fail to write to dev 30`。

> **没有**降低 `SPIRAM_MALLOC_ALWAYSINTERNAL`（4KB）：低于任务栈典型尺寸会让栈落进 PSRAM，
> 一旦任务在 flash 操作期间被调度就会崩（IDF 明确不推荐）。
> **没有**缩减 `AUDIO_RECV_STACK_SIZE`（12288）：它是 ALAC/AAC 解码的余量，未上板实测前不动。

### 取舍

- 画缓冲从 30 行×2 一路缩到 12 行×2：整页滑动峰值延迟从 49ms 升到 **51–58ms**
  （本轮纵向 + 20ms 刷新实测；早期横向版本曾到 83–85ms），仍无 stall/无冻结，
  换来的是 AirPlay 能稳定建立会话——这是本项目的核心功能，优先保证。
- 若以后要恢复滑屏顺滑：优先从 PSRAM 侧找空间（例如把更多任务栈改成 PSRAM 静态分配），
  不要再动内部 RAM 的画缓冲，除非重新核算这里的余量表。

用板载 QMI8658A 的加速度做「设备转 → UI 跟着转」，**实现 0°/180° 两档**（横屏正反）。

### 检测逻辑（`main/orientation.c`，采样复用手势任务的 10Hz 循环）

| 项 | 取值 | 说明 |
|---|---|---|
| 量程/换算 | ±4g → **8192 LSB/g** | `CTRL2=0x95`；`gesture.c` 的 `G_ONE` 曾错写 4096，见踩坑 20 |
| 角度 | `angle = atan2(ax, -ay) + offset`，归一化到 0..360 | 0°=正常竖立，180°=倒置 |
| 四档 | 0 / 90 / 180 / 270 | 45° 一档，用于日志与判断 |
| 迟滞 | **±30°**（档中心 ±30° 才接受） | 档与档之间留 **30° 死区**，抖动不切 |
| 防抖 | **500ms**（5 个 10Hz 样本） | 新方向稳定 500ms 才确认 |
| 平放豁免 | **\|az\| ≥ 0.83g（约 34° 倾角内）** | 平放/扣桌上不转屏，保持上次方向 |
| 平面内下限 | 0.29g | 姿态模糊时不动 |

**与 FLIP 静音手势的分工**：`gesture.c` 的 FLIP 用 `az < -2500` 持续 500ms（扣下静音），
本模块在 `|az|` 占主导时直接豁免、**不更新方向也不切换**——所以「平放扣下」只归静音，
「立起来转动」才归转屏，两者不会互相抢。

**竖屏（90/270）只检测、不应用**：日志会打 `detected 90°（竖屏姿态，布局不支持）`。
原因见下节取舍。

### 显示与触摸

- **0°/180°：ST7789 硬件镜像**。`bsp_display_set_rotation(deg)` 用
  `esp_lcd_panel_mirror()` 同时翻转 MX/MY（180° = 相对 0° 的两轴全反），
  分辨率仍是 320×240，LVGL 侧坐标系完全不变，**零 CPU 开销**。
- **触摸同步**：`esp_lcd_touch_set_mirror_x/y()` 与面板用同一组 mirror 位，
  否则会出现「屏转了但触点还是反的」。0° 基准为 `mirror_x=1, mirror_y=0`（与初始化一致），
  180° 时两者都取反。
- **旋转后必须全屏重绘（本轮修复的残影根因）**：只改 MADCTL 不会清掉面板 GRAM 里的旧方向内容，
  而 LVGL 只刷脏区，于是会出现「上半屏新内容 + 下半屏倒置旧内容」。现在
  `bsp_display_set_rotation()` 在 LVGL 锁内完成 mirror + 触摸同步后，调用
  `lv_obj_invalidate(lv_scr_act())` + `lv_refr_now(NULL)` 强制整屏重绘；锁同时保证
  SPI flush 不会在切镜像的瞬间进行。每次切换日志都会打印 `full redraw`。
- **为什么不做 90°/270°（取舍）**：
  1. 本工程 UI 是**固定 320×240 绝对坐标版式**（五个整页 + 320 宽状态栏 + 滑页吸附 +
     满屏卡片），改成 240×320 视口会裁切内容，等于重做全部版式；
  2. LVGL 8.3 的 `lv_disp_set_rotation()` 对 90/270 走软件旋转，需要整屏缓冲并逐像素变换，
     在 PSRAM 带宽已经很紧的情况下会明显掉帧；
  3. 桌面音箱场景里「设备放倒了」是 0/180 覆盖的主要情形，竖屏收益低。
  综上：**只做 0/180，检测仍分四档**，不交付半成品竖屏。

### 设置与持久化

- 设置页新增「旋转」开关（默认开），状态存 **NVS**（namespace `hmi`，key `auto_rot`），掉电保持；
- 同一行还有「校准」按钮与「未校准/已校准」提示（见下节），校准基准存 NVS key `orient_ref`；
- 关闭后**锁定当前方向**，检测逻辑直接返回；重新打开从当前姿态继续判断；
- 开关走意图总线（`INTENT_AUTO_ROTATE_SET`），路由器落盘并回推 `UI_EVT_AUTO_ROTATE`，
  避免 UI 与状态两份真相。

### 校准（运行时，主方法）

**IMU 的 X/Y 贴片方向不能假设**——本板实测：设备正常摆放时 `raw≈265°`，若按默认公式取 0° 档会落到
270°（竖屏档，不转屏），导致"翻转失效"。因此方向基准改为**运行时校准**：

1. 把设备摆成用户认为的**正常方向**（内容朝上、长边在下）；
2. 设置页 → 「旋转」行右侧 → 点 **「校准」**；
3. 当前**滤波后**的平面角即被记为 0° 基准，写入 NVS（namespace `hmi`，key `orient_ref`，0.1° 精度）；
4. Toast「方向已校准」，屏幕立即摆正为 0°。

之后所有档位都相对该基准计算：`rel = normalize(raw - ref)`。
`rel≈0 → det 0`、`rel≈180 → det 180`、`rel≈90/270` 仍只检测不应用。
迟滞（±30°）、防抖（500ms）、平放豁免（`|az|≥0.83g`）逻辑不变，只是角度先减基准。

- **未校准时**用编译期偏移兜底（`CONFIG_HMI_ORIENT_OFFSET_DEG`，默认 **90°**——按本板实测数据
  `raw=265 + 90 → 355 ≈ 0°` 选的最接近值）；设置页会显示「未校准」提示。
- 校准后提示变绿字「已校准」。
- 每秒日志同时给出原始角与相对角，便于现场核对：
  ```
  orient: ax=-7960 ay=633 az=-1280 |raw=265 rel=355 det=0 applied=0 auto=1 cal=0
  ```
  （`cal=0` 表示还没校准、用的是编译期偏移；校准后 `cal=1` 且 `rel` 以基准为 0）

> 校准只在 RAM/NVS 里改基准，不动硬件；换摆放场景（如从桌面立放改成壁挂）建议重新校准一次。

### 验证手段（无需动手 / 需要动手各一个）

- `CONFIG_HMI_ORIENT_SELFTEST`（默认关）：开机 5s 后用**合成加速度**走完整链路——
  「校准 raw=265」→ 相对角 0/180/270/90 → 四档判定 → 平放豁免，逐条断言 `ref/det/applied`。
  本轮实测 **5/5 PASS**（`ref=264.9°`，`rel 0/180/268/90`，平放保持），并验证了
  `display rotation -> 180/0 deg` 的整条链路；自检结束会自动恢复校准前的 NVS 基准。
- `CONFIG_HMI_ORIENT_DEBUG_CYCLE`（默认关）：400ms 内双击 BOOT 强制 0°↔180°，
  用肉眼确认旋转渲染与触摸位置（第一次点击仍会进聆听，属预期）。

## 视觉设计（参考 HEI_MAO_POD2 的设计语言）

本轮按同目录参考项目 `HEI_MAO_POD2-main`（460×460 竖屏 AMOLED）的设计语言重做了五页视觉：
**只借配色/层级/圆角/字号/动效节奏，不照抄布局**（320×240 横屏，内容区只有 192px 高）。
既有对外接口（`ui_page_*` / `ui_status_bar_*` / `ui_alert_*` / `ui_toast_*`）、手势与意图总线均未改动；
新增 `ui_mascot` 与主页状态输入（`ui_page_home_set_state/music/rms`）。

### 设计要素对照表

| 维度 | 参考项目（460×460） | 本工程落地（320×240） |
|---|---|---|
| 页面底色 | `#141414`，更深层 `#101010` | 同值；弹层卡片用 `#101010` |
| 卡片/控件 | `#303030` | 同值：卡片、次按钮、开关轨道 |
| 列表行/气泡 | `#262626` | 同值：设备行、AI 气泡、Toast |
| 滑条槽 | `#484848` | 同值：进度/滑条槽、未选中页点 |
| 主强调 | 白 `#FFFFFF`，白底黑字 | 同值：主按钮、选中 Tab、开关、滑条指示 |
| 文字层级 | 白 / `#CCC` / `#AAA` / `#888` | 同值四档（`TEXT/TEXT2/CAPTION/MUTED`） |
| 唯一点缀 | 金 `#FFD700`（充电） | 保留 token；本机无电池计，告警用红、AirPlay 用音乐紫 |
| 状态栏 | 38px，黑 20% 衬底，图标 + 时间 + 电量 | 24px，黑 20% 衬底，Wi-Fi 图标 + 身份 + 时间 + 音量 + 2px 状态底线 |
| 圆角 | 封面 16、列表行 10、控制键圆形 72 | 封面 12、卡片/行 10、按钮 12/圆形 40·52、气泡 12 |
| 阴影 | 无（`shadow_width=0`） | 无；靠表面明度分层，避免小屏脏边 |
| 动画 | 350ms `ease_out`；封面左右滑 | 220ms/150ms；整块「正在播放」区域左右滑 + 看板娘轻浮/前倾/弹跳 + 按钮 0.94 回弹 |
| 字体 | 18 号中文 binfont + Montserrat 48 大时钟 | 同 18 号 binfont + Montserrat 48 大时钟 |

### 字体方案（结论）

- 解析参考项目的 `UI_FONT_18.bin`：**7071 个字形**，cmap 覆盖 **7277 个汉字码位**；
  本工程 UI 字符串里的 **306 个不同汉字全部解析到有效字形**（源码含注释共 838 个汉字也全部命中）。
  缺的 17 个标点（空格、`% - + = > [ ] _ | ° ± · › → 「」`）由已编译进固件的
  `font_alipuhui20`（29199 字形）作为 fallback 补齐，混合排版只影响个别标点。
- 加载路径：`main/fonts/UI_FONT_18.bin` 用 `target_add_binary_data` 嵌入 Flash →
  `ui_fonts.c` 注册只读内存 `lv_fs` 驱动（盘符 `M:`）→ LVGL 8.3 `lv_font_load()` 解析；
  **不新增 SPIFFS 分区**，固件升级即同步字体。加载失败自动回退 20 号全字库，UI 不会空白。
- 内存：约 1.14MB 字形位图与约 121KB glyph 描述由 `malloc` 落到 **PSRAM**；内部 RAM 的 cmap/kern 元数据（原生分配约 **9KB**）在加载后统一复制到 PSRAM，
  再释放内部副本；净增只剩 `lv_font_t` + dsc 约 **0.2KB**（上板看 `[mem]` 复核）。
- 为什么不用 20 号全字库直接排版：18 号行高 22，更接近参考项目的紧凑层级，主页能放下
  48 号单行时钟 + 日期 + 120 看板娘的中轴竖排；全字库继续保留只为兜底。

### 各页要点

- **状态栏**：4px 竖条改为底部 2px 状态色线；左侧 Wi-Fi 图标（在线白/离线灰）、身份、20 号居中时间、14 号音量图标+数值。
- **主页（中轴竖排）**：从上到下是 48 号单行时钟（整行 320 居中）→ 18 号日期 →
  120px 看板娘（132px 根容器含 130px 光晕/圆环，x=100 居中）。没有传感器卡、功能按钮、
  右侧在线点/身份行；点看板娘 = 进入语音聆听（PTT），其他页面靠左右滑页进入。
- **聊天页**：AI 气泡 `#262626` 白字、用户气泡白底黑字，12px 圆角；底部状态区去卡片化，
  只留 1px 分隔线 + 绿色 RMS 条/琥珀思考点/白色声波。
- **音乐页**：84×84 正方形封面卡（12px 圆角 + 圆角裁剪），曲名/来源/6px 只读 `lv_bar`/时长
  在右列；控制键为 40–52px 圆形（主键白底黑图标，与参考一致）；切歌时整块 296×84
  「正在播放」区域 150ms 滑出、220ms 滑入。
- **设备/设置页**：设备行 `#262626`、开关白轨；设置页滑条槽 `#484848` + 白色指示/旋钮，
  身份按钮选中白底黑字。设备页删掉分组标题/装饰线/语音引导长句，只留 3 行设备 + 1 行数值；
  设置页标签压缩为 WiFi / 音量 / 亮度 / 身份 / 旋转 / 关于。
- **告警/Toast**：告警改为黑色 80% 遮罩 + `#101010` 圆角卡片，红色只留警告图标；
  Toast 用 `#262626` 圆角卡片，去掉描边。

### 看板娘（`ui_mascot.c`：120px JPEG 角色图 + 程序化动效）

形象来源：用户提供的蓝发 Q 版女仆头像 `main/assets/mascot_120.jpg`
（120×120 baseline JPEG，4,884 B；mascot_180.jpg 与旧 112 都不再参与编译）。接入方式：
`target_add_binary_data` 嵌入 Flash → 启动时 `ui_mascot_asset_init()` 用 esp_jpeg
解成 RGB565（`swap_color_bytes=1`，与封面同一路径），随即转成
`LV_IMG_CF_TRUE_COLOR_ALPHA`（2B 颜色 + 1B alpha，120×120 共 43,200 B PSRAM），圆外 alpha=0、
圆边 1px 线性抗锯齿；**只解码/生成一次**，LVGL 侧只创建 `lv_img`，运行时不再解码/染色。

显示：132px 根容器内放 130px 内光晕、130px 2px 状态圆环、120px 头像；圆形由**启动时
生成的 alpha 遮罩**完成，运行期**没有 `clip_corner`、没有 zoom/rotate**；状态色只改
光晕/圆环，不改 JPEG 像素。点按 120px 看板娘容器 → `INTENT_PTT`，等同原“说话”/BOOT
短按；这是主屏唯一的直接操作。

### 闪烁修复（本轮）

根因：LVGL 8.3 对 `lv_img` 做 `transform_zoom` / `transform_angle` 时每帧走软件重采样；
父容器再开 `clip_corner` 时每帧额外加 radius mask。120px 图在 12 行 SPI 分块刷新下叠加
这两者，容易出现一闪一闪/边缘撕裂，也会拉长 LVGL gap。修法：
- 启动时一次性把 RGB565 转成带圆形 alpha 的 `TRUE_COLOR_ALPHA` 缓冲，圆外透明；
- 运行期只做 `lv_obj_set_x/y` 位置动画（不缩放、不旋转）；
- 状态色只改光晕/圆环，光晕透明度 50ms 更新一次；
- 删除图片容器的 `clip_corner`/`radius`/`transform_pivot`。

| 状态 | 光晕/圆环 | 动作 |
|---|---|---|
| IDLE | 蓝 `#7FB5FF` | 上下轻浮 ±4px / 2s + 偶尔左右轻移 ±3px（代替歪头旋转） |
| LISTENING | 绿 `#5FD68A` | 向下 2px 前倾；光晕/圆环强度跟随真实麦克风 RMS |
| THINKING | 琥珀 `#FFC857` | 头顶三点轮转 + 左右轻移 ±2px |
| SPEAKING | 白 `#FFFFFF` | 260ms 快速弹跳（只改 y） |
| MUSIC | 紫 `#B9A7FF` | 左右摇摆 ±4px / 320ms + 右上音符（当前无播放侧 RMS，用固定节奏） |
| ALERT | 红 `#FF6B6B` | 快速左右抖动 ±3px / 90ms + 红色光晕脉动；全屏告警卡片会遮住大部分看板娘 |

根容器 132px、图像 120px（6,6）；浮/前倾/轻移/弹跳/摇摆/抖动全部是 x/y 位置动画，
只重绘 120px 图像与 132px 光晕区，没有视频、全屏动画或图片重采样。

### 文字精简

- 主页：删“体感…”长句、三张传感器卡、三个功能按钮、右侧在线点/身份行；只留 48 号单行时钟 + 日期 + 120 看板娘。传感器信息只在设备页保留。
- 设备页：删“客厅环境”分组标题、两段装饰线、语音引导长句；只留 3 行设备 + 1 行数值。
- 设置页：屏幕亮度→亮度、自动旋转→旋转、方向校准→校准、建议校准→未校准、Wi-Fi→WiFi；
  去掉 SSID 后的 `›` 和“v1.1 ·”前缀。
- 音乐页：本地TF卡→本地、`AirPlay · iPhone 投放`→`iPhone 投放` / `已连接`。
- 聊天/告警/Toast：状态词与提示缩短（聆听…/思考…/回复…、烟雾报警、知道了、下一首…）。
  对话气泡正文仍保留完整内容，只精简界面 chrome。

### 动效清单（全部小面积）

- 页面切换：纵向滑动 + scroll-snap（松手后按速度吸附到相邻页，LVGL 上限 400ms）；首尾循环只滑一页高度。
- 按钮：按下 0.94 缩放 90ms、松开 160ms 回弹；覆盖主页/音乐/设置/告警按钮。
- 看板娘：轻浮/前倾/轻移/弹跳/摇摆/抖动 + 光晕；只重绘 120px 图像与 132px 光晕（x/y 位置动画）。
- 音乐页：切歌整块 296×84 滑出/滑入（下一首左出右进、上一首反向）；进度条平滑过渡（保留）。

### 本轮上板实测（2026-10-25）

- 构建：项目源码 **0 error / 0 warning**；clean build 仅有 1 条来自
  `managed_components/espressif__esp_lvgl_port` 的 deprecated 声明警告（上游依赖自身，未改）。
  当前版本 **8,680,784 B（`0x847550`）**，已烧入。
- 字体：`UI_FONT_18 loaded: meta->PSRAM=15583 B`；看板娘 RGBA 43,200 B 在 PSRAM。
- 启动：`[mem] ui built: internal=171483 B (largest 131072 B)`；
  `[service ready] ... 会话模拟 4/4 建成, 建后 free≈13–18 KB`（Wi-Fi/mDNS 分配有 ±2KB 波动）。
- 送屏：`LCD SPI: 80 MHz, flush chunk 7680 B, trans_queue_depth 20, max_transfer 153600 B`。
- 纵向压测：60 次切页 `max gap=58/53/51ms`，无 SPI 错误、无 stall；
  两次循环日志：
  `wrap start first->last (scroll_y=-30)` → `wrap -> page 4 (moved page screen y 24 -> 24, scroll -192 -> 768)`；
  `wrap start last->first (scroll_y=798)` → `wrap -> page 0 (moved page screen y 24 -> 24, scroll 960 -> 0)`。
- Toast：`show "已联网" (new 2000 ms)` @5734ms → `auto-hide after 2000 ms` @7744ms。
- HAP 配对（本轮）：`tools/hap_pair_probe.py --flags 0` → `M4 proof match: True`、
  `M6 accessory signature OK`（非 transient，完整 M1–M6）；`--flags 0x10` → `M4 proof match: True`
  （AirPlay 瞬时配对）。板子日志：`srp: client proof OK`、`M6: accessory proof sent (140 B)`。
- `rtsp_client` 栈 6K→**8K**：libsodium Ed25519 验签需要；启动 `4/4` 仍通过（free≈15.2KB）。
- 仍存在偶发 500ms LVGL gap（本轮 10.8s / 15.4s / 40.2s / 58.0s 各一次，`queue=0/1`）：
  与基线一致，非本次改动引入；期间无 SPI 错误/崩溃，疑似 Wi-Fi/系统高优先级任务在 Core0 上的长临界区，
  已作为遗留项保留观察。
- 实屏滑动手感、残留撕裂是否消失，需用户最终确认（触摸无法从串口注入）。

### 与参考项目的取舍

1. **屏幕比例**：参考是 460×460 方形、封面 240×240、看板娘 150px；本工程内容区只有
   320×192，音乐页封面缩到 84×84、看板娘居中的 120px（132px 根容器），控制键 40/52（参考 72）。
2. **动画面积**：参考的 350ms 全封面滑动需要更大的绘制预算；本工程画缓冲仍是 **12 行双缓冲
   内部 DMA RAM**，只做 296×84 小面积整行滑动与淡变，不做全屏动画。
3. **状态色**：参考项目基本是白 + 金；本工程保留聆听绿/思考琥珀/告警红/音乐紫作为功能状态色
   （小屏需要一眼识别），但降低饱和度，并收进 2px 底线/小圆点，整体仍是单色层级。
4. **看板娘与背景动画**：参考项目的 MJPEG 锁屏/视频背景不移植；这里用 120px JPEG
   角色图 + 132px 光晕/圆环，动画限制在图像/光晕小区域，避免 12 行画缓冲下的整屏重绘。
5. **文字密度**：参考项目本身文字很少；按本轮要求进一步删掉说明性长句，状态尽量用图标、
   颜色和看板娘表达，保留的只有日期、数值、设备名和必要提示。
6. **字体**：中文从 20 号降到 18 号，行高 22；大时钟沿用参考锁屏的 Montserrat 48。

## 踩坑记录（本机环境）

1. **python3 缺失**：`/opt/homebrew/bin` 只有 `python3.14` 没有 `python3` 软链，`export.sh` 报 "Python 3.10+ is not installed"。解法：`ln -sf /opt/homebrew/bin/python3.14 /tmp/pybin/python3` 并把该目录垫到 PATH 最前。
2. **中文路径 + picolibc**：工程在「毕业设计esp32」中文目录下时，IDF v6 默认的 picolibc 会生成 `-specs=<工程路径>/build/specs/picolibc.specs` 编译 flag；`tools/cmake/toolchain_flags.cmake` 把它写进 gcc 响应文件（`build/toolchain/cflags`）时**非 ASCII 字符被丢弃并断行**，gcc 报 `cannot read spec file '.../\x0aesp32/...'`。实测 gcc 本身处理中文 `-I`/`-specs` 参数没问题，是响应文件生成环节的 bug。解法：sdkconfig.defaults 里 `CONFIG_LIBC_NEWLIB=y`（ldflags 响应文件不含路径，可安全中文路径构建）。
3. **esp_codec_dev 版本**：见上「组件依赖」。
4. **ES7120_SEL_MICx 改名**：1.6.x 中已更名为 `ES7210_SEL_MICx`。
5. **`-Werror=cast-function-type`**：LVGL 8.3 的 `lv_coord_t` 是 int16，动画 exec 回调不能把 `lv_obj_set_x`/`lv_obj_set_style_opa` 强转过去，需写包装函数。
6. **LVGL 8.3 没有 `lv_timer_get_user_data()`**（v9 才有）：自定义数据要从 `lv_timer_t->user_data` 取。
7. **AirPlay 移植**：见上「上游代码相对 IDF v6 的移植改动」；另外 `audio_output.c` 的 I2S 通道创建必须删掉，否则第二个 TX channel 会让 `i2s_new_channel` 直接失败。
8. **借用通道的事件回调时序**（真机死锁重启的根因）：ESP-IDF 要求 `i2s_channel_register_event_callback()` 必须在 `i2s_channel_enable()` **之前**调用；AirPlay 借用 BSP 句柄时通道已被 BSP enable → `ESP_ERR_INVALID_STATE` → `ESP_ERROR_CHECK` → abort 重启循环（白屏闪烁即背光亮起但崩溃在 UI 绘制前）。解法：注册前先 `i2s_channel_disable()`、注册完再 `i2s_channel_enable()`（`audio_output_init()`）。
9. **`/tmp/pybin` 会被系统清空**：macOS 重启/定期清理 /tmp 后 python3 软链消失，`export.sh` 又报 "Python 3.10+ is not installed"。重新 `mkdir -p /tmp/pybin && ln -sf /opt/homebrew/bin/python3.14 /tmp/pybin/python3` 即可。
10. **`source export.sh` 不能接管道**：`source ... | tail` 会让 source 在子 shell 执行、环境变量全丢（现象：source 看似成功但 `idf.py: command not found`）。要过滤输出用重定向 `>/dev/null 2>&1`。
11. **`mdns` 不再是 IDF 内置组件**：IDF v6 需要 `espressif/mdns` 托管组件（已在 `components/airplay_esp32/idf_component.yml` 声明）。
12. **`esp_codec_dev_open()` 对已打开的设备是 no-op**（内部 `if (dev->input_opened || dev->output_opened) return ESP_OK;`）。所以切采样率/格式必须先 `esp_codec_dev_close()` 再 `open()`，否则时钟根本不会重配（BSP 的 `bsp_codec_set_out_fs()` 已按这个顺序实现）。
13. **封面开关有两处**：`CONFIG_ENABLE_AIRPLAY_ARTWORK` 不只控制是否解析，还决定 mDNS `md` 记录里带不带 `1`（artwork 类型）。关着时 iPhone 不会发图。**改 Kconfig 的 default 不会覆盖已存在的 sdkconfig**——新增/改默认值后要么显式改 `sdkconfig`，要么重新生成配置，否则代码里的 `#ifdef` 永远走不到。
14. **IMU 摇晃误报（本板实测）**：静置时约每 1.6s 报一次 `gesture: SHAKE`（`SHAKE_DELTA_TH` 相对本板加速度噪声偏低）。它会在音乐页把真实曲名换成假曲目，因此已在「AirPlay 会话进行中」屏蔽摇晃切歌；根因在 `gesture.c` 的阈值/滤波，属既有问题，未在本次改动。
15. **`#if CONFIG_xxx` 与未定义符号**：`#if` 里引用未定义的 `CONFIG_*` 会静默按 0 处理（不加 `-Wundef`），于是"加了自检却永远不执行"。新增 Kconfig 后务必确认 `sdkconfig` / `build/config/sdkconfig.h` 里真的有这一项。
16. **提示音任务会顺手关功放**：`tone_task` 在 `tone_run()` 返回后若队列为空会 `pa_en(0)`。AirPlay 会话期间提示音是"立即返回（闪避）"，这会把正在播放的 AirPlay 一起静音。已改为 `!audio_out_airplay_active()` 时才关 PA——排查"AirPlay 没声音"时这类跨模块的静音副作用最容易被忽略。
17. **LVGL 画缓冲不要放 PSRAM（本板实测会卡死）**：`buff_spiram=true` 时 LCD 的 SPI DMA 从 PSRAM 取数，AirPlay 的抖动缓冲/解码/封面把 PSRAM 带宽压住后 SPI 报 `DMA TX underflow detected`，传输失败 → `on_color_trans_done` 不回调 → `lv_disp_flush_ready()` 永不执行 → LVGL 任务 100% 空转、UI 永久卡死；因为 Task WDT 没开 PANIC，只会每 5s 打印 `CPU 0: LVGL task` 而不重启，表现就是"卡死"。改用 `buff_dma=true, buff_spiram=false`（内部 DMA 内存）后彻底消失；当前配置为 12 行 × 2 缓冲 = 15.4KB（为 AirPlay 让内存，见踩坑 25）。**判断方法**：卡死时看串口有没有 `spi_master: DMA TX underflow detected` / `io tx param failed`。
18. **解码任务不能放自由核**：`buff_audio`（TCP 收包 + ALAC/AAC 解码，prio 5）原来未绑核，一旦落到 UI 核就会持续抢占 prio 4 的 LVGL，滑屏明显发涩。所有音频相关任务现统一绑 Core 1（见「任务绑核与 UI 卡顿」）。
19. **`uxTaskGetStackHighWaterMark()` 在 ESP-IDF 返回字节数**（不是 FreeRTOS 原生的"字"）；LVGL 任务栈 6144B，实测高水位约 3156B（最深用过约 3KB），余量约一半。
20. **QMI8658A 的量程换算写错 2 倍 → 静置"摇晃误报"**：`CTRL2=0x95` 是 **±4g，8192 LSB/g**，而 `gesture.c` 的 `G_ONE` 长期按 4096（±8g）写，静止时 `||a|-1g| ≈ 4000 > SHAKE_DELTA_TH(3400)`，于是每 600ms 窗口必报 3 次 SHAKE。改成 8192 后静置彻底安静。**教训**：加速度阈值一定要先核对量程对应的 LSB/g，并打印一次静止读数验证（本板实测 `az≈-8079`）。
21. **QMI8658 初始化有两个坑**：① `WHO_AM_I != 0x05` 时原代码 `while(...)` 死循环，IMU 虚焊/不在会把整机启动卡死 → 改成有限重试后报错返回；② 软复位后只等 10ms 就写配置，手册要求 ≥15ms，配置可能整段丢失 → 改为 30ms，并**回读 CTRL1/2/3/7 校验**（本轮实测 0x40/0x95/0xd5/0x03 全对，数据才正常）。没有回读校验时，配置丢失只会表现为"数据一直是垃圾"，很难定位。
22. **`ESP_LOGD` 可能被整体编译掉**：`CONFIG_LOG_MAXIMUM_LEVEL=3(INFO)` 时 DEBUG 日志的字符串和调用都不会进固件，运行时 `esp_log_level_set(tag, DEBUG)` 也没用。要用 DEBUG 级日志（如姿态校准），必须在 sdkconfig 里开 `CONFIG_LOG_MAXIMUM_LEVEL_DEBUG=y`。
23. **IMU 读数无效（全 -32768）时不要先怀疑传感器坏**：先看 `STATUS0` 与寄存器回读。本次现象是"配置没写进去 + 读失败后保留栈垃圾"，根因是复位等待不足与死循环吞掉了错误。
24. **IMU 轴向不可假设，桌面设备的方向检测必须支持运行时校准**：本板正常摆放实测 `raw≈265°`，按理论公式会落到 270°（竖屏档）导致"翻转失效"。编译期偏移只能改一次试一次（远程猜轴要反复烧录），最终改为**设置页一键校准**——把当前滤波后角度记为 0° 写 NVS，之后全部相对计算。编译期 `CONFIG_HMI_ORIENT_OFFSET_DEG=90` 只作未校准时的兜底。**教训**：凡是依赖 IMU 贴片方向的算法（转屏/步态/指向），产品化都要给运行时校准入口，别把轴向写死在代码里。
25. **内部 RAM 与 PSRAM 的分工：画缓冲进内部 RAM 救滑屏，却把 AirPlay 接收任务挤死了**：LVGL 画缓冲从 PSRAM 挪进内部 DMA RAM（38.4KB）修好滑屏卡死后，内部 RAM 只剩 7.6KB；AM 连接时 `audio_recv`（12KB 栈）创建失败 → 客户端报「无法选取 AirPlay 装置」。**教训**：任何"把缓冲从 PSRAM 挪进内部 RAM"的改动，都要同时看 `free internal` 与**最大连续块**，并按"会话期还要新建哪些任务"预留余量；改内存布局必须做一次"会话模拟"（同时建出会话期所有任务）再交付。本次的释放组合见 README「内部 RAM 预算」。
26. **bplist 里的中文设备名会毁掉整个 /info**：`bplist_write_ascii_string()` 用 ASCII 标记写 UTF-8 中文，产出的 bplist 不是合法 plist（Python `plistlib` 直接报 "InvalidFile"），而 AirPlay 2 的 `GET /info` 走的正是 bplist——客户端拿不到 `audioFormats` 就**不会发带 streams 的 SETUP**，表现为"会话建立、RECORD 成功、rx=0"。修复：非 ASCII 字符串按 bplist 规范写 UTF-16BE（0x6X）。**教训**：手写序列化格式时，字符串编码必须按规范区分 ASCII/Unicode，不能假设设备名是英文。

## 功能 ↔ 操作对照

| 操作 | 效果 |
|---|---|
| 上下滑屏（首尾循环） | 主页 / 聊天 / 音乐 / 设备 / 设置 五页切换，页点联动；末页继续上推回首页、首页继续下拉回末页 |
| 点主页看板娘 或 BOOT 短按 | 切聊天页 + 绿波纹 + "叮"声 → 聆听（音量条=**真实麦克风 RMS**）→ 5s 或再按一下 → 思考三点 1.5s → 播合成旋律 + AI 气泡 → 回待机 |
| BOOT 长按 3s | 深色告警卡片（红色警告图标）「烟雾报警」+ 循环警报音；点 [知道了] 或再短按 BOOT 解除 |
| 屏幕朝下扣 0.5s | 静音（PA 关）+ 熄屏 + Toast；翻回恢复 |
| 摇晃（在音乐页） | 下一首：AirPlay 会话中走 DACP，无会话走本地假曲目 |
| 音乐页 ⏮ / ⏯ / ⏭ | AirPlay 会话中走 DACP 真实控制；无会话保持本地演示（⏮ >3s 先回本曲开头） |
| 静置后拿起 | 背光恢复 |
| 设备页开关 | 菊花 0.5s 模拟回执 → 翻转 + Toast |
| 设置页滑条 | 音量真实调 ES8311，亮度真实调 LEDC 背光 |
| 点状态栏身份 | 爸爸/妈妈/访客 循环切换 |
| **立起设备并转动 180°** | **屏幕跟随翻转（硬件镜像，触摸同步）；平放在桌上不转** |
| 设置页「旋转」开关 | 开/关姿态转屏，状态存 NVS |
| 设置页「校准」按钮 | 把当前姿态记为 0°（写 NVS）；未校准时旁边显示「未校准」 |
| **iPhone 隔空播放选「ESP32 音箱」** | **AirPlay 2 投送：音乐页 Toast + 状态色变紫 + 真实曲名 + 音量同步；停止投送回主页** |
| 开机联网后 | 状态栏 Wi-Fi 图标变亮、设置页显示真实 SSID/IP、时钟与日期切真实时间 |

## 文件结构

```
szpi_hmi_demo/
├── CMakeLists.txt  partitions.csv  sdkconfig.defaults  README.md
├── tools/hap_pair_probe.py      # 主机侧 HAP M1–M6 回归（SRP/Ed25519/ChaCha20）
├── components/
│   └── airplay_esp32/          # AirPlay 2 接收器（移植自 rbouteiller/airplay-esp32）
│       ├── CMakeLists.txt  Kconfig.projbuild  idf_component.yml
│       ├── include/airplay_esp32.h   # 对外 API：注入 I2S TX 句柄 + 音频钩子 + 事件回调
│       └── src/
│           ├── airplay_esp32.c       # 胶水：服务启动 + rtsp_events → 回调 + 会话任务
│           ├── audio/ rtsp/ hap/ plist/ network/   # 上游协议实现（按 IDF v6 做了少量移植）
│           ├── dac/ resampler/       # 上游的 DAC 抽象与 sinc 重采样器
│           └── shims/                # 垫片：led(空) / buttons(空) / wifi(只读查询) / a2dp_sink(空)
└── main/
    ├── CMakeLists.txt  Kconfig.projbuild  idf_component.yml
    ├── esp32_s3_szp.c/h     # BSP：I2C(i2c_master)/PCA9557/QMI8658/ST7789+FT5x06+LVGL/LEDC 背光
    │                        #    + 音频（ES8311 播放 / ES7210 四麦）+ I2S 仲裁接口
    ├── wifi_net.c/h         # Wi-Fi station（NVS 凭据 / 指数退避重连）+ SNTP 对时
    ├── audio_out.c/h        # 音频输出仲裁：AirPlay 与提示音共用一个 I2S TX
    ├── font_alipuhui20.c    # 阿里普惠 20 号全字库（C 数组，兜底/生僻字/动态文案）
    ├── fonts/UI_FONT_18.bin # 18 号中文 binfont（参考 HEI_MAO_POD2，嵌入 Flash）
    ├── ui_fonts.c/h         # 只读内存 lv_fs + lv_font_load（失败回退 alipuhui20）
    ├── ui_intent.c/h        # 意图总线 + UI 事件队列（LVGL 任务内 drain）
    ├── ui_theme.c/h         # 配色/字体/布局常量 + 控件样式助手 + 假时钟/真实时钟双路径
    ├── ui_status_bar.c/h    # 全局状态栏（Wi-Fi 图标/身份/时间/音量/2px 状态底线）
    ├── ui_pages.c/h         # 五页容器（纵向滑动吸附 + 首尾循环）+ 页点指示器
    ├── ui_page_home.c/h     # 中轴主屏（48 号单行时钟 + 日期 + 120 看板娘）
    ├── assets/mascot_120.jpg # 看板娘 120×120 角色图（4.9KB JPEG，嵌 Flash；180/112 旧图未用）
    ├── ui_mascot.c/h       # 看板娘：120px JPEG/启动 alpha 圆形遮罩/光晕圆环 + 状态动效
    ├── ui_page_chat.c/h     # 聊天页（气泡流 + 聆听/思考/说话动画区）
    ├── ui_page_music.c/h    # 音乐页（AirPlay 来源行 + 真实曲名）
    ├── ui_page_device.c/h   # 设备页（3 行开关 + 一行数值）
    ├── ui_page_settings.c/h # 设置页（WiFi 行 / IP / 旋转开关 / 校准，均为真实值）
    ├── ui_alert.c/h         # 告警弹窗（黑色遮罩 + 深色卡片，红色只留图标）
    ├── ui_toast.c/h         # 底部 Toast（#262626 圆角卡片，硬性 2s 自消，单对象不叠加）
    ├── ui_effects.c/h       # 唤醒绿色波纹等动效
    ├── tone_gen.c/h         # 正弦合成提示音（ding/dong/click/旋律/siren）→ audio_out
    ├── gesture.c/h          # QMI8658A 手势：翻转静音/摇晃切歌/拿起亮屏
    ├── orientation.c/h      # 姿态自动旋转：四档检测/迟滞/防抖/平放豁免 → 0°/180° 硬件镜像
    └── main.c               # 初始化序列 + BOOT 键 + 麦克风 RMS 任务 + intent_router
```

## 架构说明

```
BOOT键/IMU/触摸 ──intent──▶ intent_queue ──▶ intent_router（mainTask）
                                                  │ 状态机迁移 + 硬件动作（codec/背光/PA）
                                                  ▼
                                          ui_evt 队列 ──▶ lv_timer drain（LVGL 任务内）
                                                  │        全部控件操作只在这里发生
                                       麦克风 RMS 任务 ──┘（聆听期实时喂音量条）

Wi-Fi/SNTP（wifi_net.c）──intent──▶ 同上（NET_UP/NET_DOWN/TIME_SYNCED）
AirPlay（airplay_esp32 组件）──回调──▶ 同上（AIRPLAY_BEGIN/END/PLAYING/VOLUME/META）
      └── 音频路径：AirPlay 播放任务 ──┐
                                     ├──▶ I2S1 TX（BSP 持有）──▶ ES8311 ──▶ 功放
          本机提示音（tone_gen）──────┘      （audio_out.c 仲裁：会话期提示音闪避）
```

- 状态单一数据源：音量/亮度/身份只在路由器里有一份，UI 各处订阅同步。
- LVGL 单线程：外设与定时器一律投事件，不直接碰控件。
- 音频输出单一拥有者：I2S1 TX 归 BSP，AirPlay 与提示音通过 `audio_out` 互相让路。
