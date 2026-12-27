# szpi_hmi_demo —— 家居智能管家 HMI Demo

基于立创·实战派 ESP32-S3（N16R8）的毕业设计终端：320×240 触摸屏、LVGL 8.3、ES8311/ES7210、QMI8658A，并作为 AirPlay 2 音箱供 iPhone/Mac 投送。传感器、对话与设备回执仍为演示数据；Wi-Fi、SNTP、AirPlay、音量和告警音频走真实硬件路径。

## 构建与烧录

本机验证环境为 ESP-IDF v6.0.1：

```bash
export IDF_PYTHON_CHECK_CONSTRAINTS=no
source /Users/chobits/.espressif/v6.0.1/esp-idf/export.sh

idf.py set-target esp32s3   # 首次或切换目标时
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor
```

Wi-Fi 凭据、设备名和音频自检入口在 `idf.py menuconfig` 的“家居智能管家”配置中。修改凭据后如需清除已持久化的 NVS 配置，可执行 `idf.py erase-flash` 再烧录。

### esp_lvgl_port 1.4.0 本地补丁（clean clone 必做）

`managed_components/` 被 `.gitignore` 忽略，组件管理器重装会覆盖其中的本地修改。仓库因此在 `patches/esp_lvgl_port_1.4.0.patch` 跟踪了与注册中心 **espressif/esp_lvgl_port 1.4.0** 的完整差异；补丁用于避免 100Hz FreeRTOS tick 下 `pdMS_TO_TICKS(1~9)` 变成 0 而引起 LVGL 忙等。

干净克隆首次拉取组件，或删除/重装 `managed_components/` 后，执行：

```bash
idf.py reconfigure   # 按 dependencies.lock 拉取 esp_lvgl_port 1.4.0
cd managed_components/espressif__esp_lvgl_port
patch -p1 < ../../patches/esp_lvgl_port_1.4.0.patch
cd ../..
idf.py build
```

已打补丁的文件头有 `LOCAL PATCH 勿覆盖` 横幅；重复执行 `patch` 时若提示已应用，不要反向套补丁。补丁只修改 `esp_lvgl_port.c`，其余组件文件保持注册中心版本。

### esp_cam_sensor 2.7.0 本地补丁（DVP GPIO ISR 只安装一次 + DVP DMA 缓冲迁移 PSRAM）

`patches/espressif__esp_cam_sensor_2.7.0_dvp_isr_once.patch` 让 DVP 控制器创建时不再重复调用
`gpio_install_isr_service()`：应用在 `boot_key_init()` 安装一次 GPIO ISR service，并通过
`hmi_gpio_isr_service_ready()` 告知驱动；驱动自身也保留静态一次安装兜底。同时把
`CONFIG_CAM_CTRL_DVP_DMA_BUFFER_SIZE` 的 DVP DMA 弹跳缓冲从内部 RAM 迁到 PSRAM
（`MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA`，S3 的 AHB GDMA 支持访问 PSRAM，并配合 64B 对齐与
Cache WriteBack/Invalidate），内部 RAM 不足时保留回退内部 RAM 的兜底。组件重装后套用：

```bash
cd managed_components/espressif__esp_cam_sensor
patch -p1 < ../../patches/espressif__esp_cam_sensor_2.7.0_dvp_isr_once.patch
cd ../..
```

## 当前 UI：三页全屏，无状态栏

| 页面/层 | 内容与操作 |
|---|---|
| 小安主页 | 时钟、日期、144px 动态小脸、语音状态与反馈 |
| 音乐页 | 封面、音频频谱、播放/上一首/下一首；右上角实时显示音量图标与百分比 |
| 设备页 | 三个演示设备开关及状态回执 |
| 屏保层 | 独立大时钟与睡眠小脸，不占页面序号 |
| 告警层 | 最高优先级红色告警与循环警笛，解除后恢复原状态 |

- 三页为 320×240 全屏纵向滚动、吸附，不循环；右侧三个页点可直接跳页。
- 不再有全局状态栏、聊天页或设置页；时间由主页/屏保显示，网络状态由全局小脸状态弧与设备页呈现。
- 音量由 `s_volume` 单一数据源维护，本机调节和 AirPlay 远端音量都通过 `UI_EVT_VOLUME` 更新音乐页。
- v3 不使用身份切换，旧设置页与身份切换事件已删除。
- 全局 30px 小脸在设备页隐藏，避免压住设备卡左上圆角；30px 开口嘴保留至少 1px 缝隙。
- LVGL 控件只在 LVGL 任务上下文操作；外设、网络和 AirPlay 回调一律先投意图/事件。性能监控 `CONFIG_LV_USE_PERF_MONITOR` 保留。

## 音频输出与告警安全

I2S1 TX 由 BSP 持有，本机提示音和 AirPlay 不各自创建通道。`audio_out` 是唯一仲裁入口：

- 本机提示音：16kHz / 16bit / 立体声；AirPlay：44.1kHz / 16bit / 立体声。
- `audio_out` 锁覆盖 codec 采样率、`playback_active`、麦克风与 PA 的状态迁移；锁顺序固定为 `audio_out -> playback_lock`，会话任务与告警任务不能交错成“44.1k PCM 写入 16k codec”。
- `audio_begin` 任一步失败都会中止播放激活、保持 PA off 并恢复本机参数，不在错误采样率下强行出声。
- 正常告警暂停保留接收缓冲与时序锚点；真正会话结束执行 DMA 复位、receiver flush、重采样与 cursor 清场。
- 停写 250ms 未确认时，不在写任务仍可能活跃的情况下复位 DMA；本机仲裁状态先释放，会话任务每 100ms 重试完整清场，避免 `s_airplay_active`、44.1k codec、PA/mic 状态永久滞留。
- 连续 late-drop 超过 2 秒会使旧锚点失效并以 `quick_start` 重启 playout，避免长告警/TCP 背压后的无限丢帧。
- 告警期间 `s_alert_override` 强制警笛音量；AirPlay 开始不得抢输出，AirPlay 结束不得关闭告警 PA。解除告警时根据当前会话是否仍存在决定恢复 AirPlay 或保持本机输出。

## 主要目录

```text
szpi_hmi_demo/
├── patches/esp_lvgl_port_1.4.0.patch  # 可复现的 LVGL port 本地补丁
├── components/airplay_esp32/          # AirPlay 2 协议、接收、时序与播放
├── main/
│   ├── main.c                         # 初始化与意图路由器/告警状态机
│   ├── audio_out.c/h                  # 唯一音频仲裁与 codec/PA 状态迁移
│   ├── tone_gen.c/h                   # 本机提示音和循环警笛
│   ├── ui_pages.c/h                   # 三页全屏容器与页点
│   ├── ui_page_home.c/h               # 小安主页
│   ├── ui_page_music.c/h              # 音乐控制、封面、频谱与音量显示
│   ├── ui_page_device.c/h             # 设备演示
│   ├── ui_face.c/h                    # 大小动态小脸；设备页隐藏全局小脸
│   ├── ui_screensaver.c/h             # 独立屏保层
│   ├── ui_alert.c/h                   # 全屏告警层
│   └── ui_intent.c/h                  # 意图总线与 LVGL 事件队列
└── dependencies.lock                  # 托管组件版本锁定
```

## 验证

```bash
export IDF_PYTHON_CHECK_CONSTRAINTS=no
source /Users/chobits/.espressif/v6.0.1/esp-idf/export.sh
idf.py build
```

建议真机回归：三页滑动与页点、音乐页音量同步、设备页小脸隐藏、四种告警/AirPlay 交叉组合、AirPlay 断开与重连、长告警后恢复播放，以及停写超时后的本地提示音恢复。
