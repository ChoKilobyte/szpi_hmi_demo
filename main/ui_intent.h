#pragma once

/*
 * ui_intent —— 意图总线 + UI 事件队列（《人机交互界面设计》§2 的落点）
 *
 * 外设任务（BOOT 键 / IMU / 触摸回调）只投 intent，不碰 UI；
 * mainTask 里的 intent_router 消费 intent，做状态机迁移，再投 ui_evt；
 * ui_evt 由 LVGL 任务上下文里的 lv_timer  drain 后执行真正的控件操作，
 * 保证「LVGL 单线程绘制」纪律。
 */

#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#ifdef __cplusplus
extern "C" {
#endif

/*---------------- 系统状态（对齐系统交互设计方案 §3.1，demo 精简版） ----------------*/
typedef enum {
    UI_STATE_IDLE = 0,   // 待机
    UI_STATE_LISTENING,  // 聆听
    UI_STATE_THINKING,   // 思考
    UI_STATE_SPEAKING,   // 播报
    UI_STATE_ALERT,      // 告警（最高优先级，打断一切）
} ui_state_t;

/*---------------- 意图（外设 → 路由器） ----------------*/
typedef enum {
    INTENT_WAKE = 0,     // 唤醒（等价于唤醒词检出）
    INTENT_PTT,          // BOOT 短按 / 主页[说话]（PTT，免唤醒进聆听）
    INTENT_FLIP_DOWN,    // 屏幕朝下 → 静音熄屏
    INTENT_FLIP_UP,      // 翻回 → 恢复
    INTENT_SHAKE,        // 摇晃 → 音乐页=下一首
    INTENT_PICKUP,       // 拿起 → 背光恢复
    INTENT_ALERT_DEMO,   // BOOT 长按 3s → 告警演示
    INTENT_ALERT_REAL,   // text = "smoke"/"mijia"：真实 home/alert（与演示同路径）
    INTENT_ALERT_DISMISS,// 解除告警（[知道了] / 告警时短按 BOOT）
    INTENT_VOL_UP,       // 音量+
    INTENT_VOL_DN,       // 音量-
    INTENT_VOL_SET,      // payload = 0..100（本机/远端音量同步）
    INTENT_BRIGHTNESS_SET, // payload = 10..100（设置页亮度滑条）
    INTENT_MUSIC_NEXT,   // 下一首（⏭ / 摇晃 同一路由）
    INTENT_MUSIC_PREV,   // 上一首（⏮；>3s 先回本曲开头）
    INTENT_MUSIC_TOGGLE, // 播放/暂停
    INTENT_NAV_PAGE,     // payload = 页号（页点/按键快捷跳转）
    INTENT_DEVICE_TOGGLE,// payload = 设备序号（旧设备页，模拟回执；仅兼容保留）
    INTENT_DEVICE_SET,   // payload = 行号(0..2)，payload2 = 期望 0/1，generation = 快照代际
    /* 网络（wifi_net.c 投递；payload 含义见注释） */
    INTENT_NET_UP,       // payload = RSSI(dBm)：已连上 AP 且拿到 IP
    INTENT_NET_DOWN,     // payload = 断开原因码：掉线（重连由 wifi_net 自行退避）
    INTENT_TIME_SYNCED,  // SNTP 对时成功：UI 假时钟切真实时间
    /* AirPlay（airplay_app.c 投递） */
    INTENT_AIRPLAY_BEGIN,// 会话建立（RTSP SETUP/PLAY）
    INTENT_AIRPLAY_END,  // 会话结束（TEARDOWN/断开）
    INTENT_AIRPLAY_PLAYING, // payload = 0/1：播放 / 暂停
    INTENT_AIRPLAY_VOLUME,  // payload = 0..100：远端（iPhone）音量
    INTENT_AIRPLAY_META,    // text = "曲名 - 艺术家"：元数据
    INTENT_AIRPLAY_PROGRESS,// payload = 位置(s)，payload2 = 总时长(s)
    /* 屏幕方向（姿态自动旋转 + 快捷页手动翻转） */
    INTENT_ROTATE,          // payload = 0/180：应用显示方向（硬件镜像 + 触摸同步）
    INTENT_ROTATE_DISPLAY,  // 手动翻转 0°/180°，并关闭自动旋转（写 NVS）
    INTENT_AUTO_ROTATE_SET, // payload = 0/1：快捷页自动旋转开关（写 NVS）
    INTENT_ORIENT_CALIBRATE,  // 设置页「校准」：当前姿态记为 0° 基准（写 NVS）
    /* 以下由 esp_timer 超时回调投回总线，驱动聆听→思考→播报→待机流程 */
    INTENT_T_LISTEN_END, // 聆听 5s 到（或再次 PTT）
    INTENT_T_THINK_END,  // 思考 1.5s 到
    INTENT_T_SPEAK_END,  // 播报（合成旋律）结束
    INTENT_EMOTION,      // text = 小智 emotion 字符串，覆盖式更新表情
    INTENT_SCREENSAVER_ENTER, // 独立屏保层进入：路由器降低背光
    INTENT_SCREENSAVER_EXIT,  // 触摸/拿起/唤醒退出：恢复原亮度
    /* 摄像头环境光自动亮度（架构文档 §10.3） */
    INTENT_AUTO_BRIGHTNESS_TARGET, // payload = 10..100：只能由 auto_als 投递
    INTENT_T_BACKLIGHT_RAMP,       // 内部定时器：mainTask 执行自动限速斜坡
    INTENT_AUTO_BRIGHTNESS_SET,    // payload = 0/1：快捷控制页自动亮度开关
    /* 语音 AI 链路（《架构_语音AI链路》§8 / §10） */
    INTENT_MQTT_STATE,             // payload = 0/1：MQTT 连接状态（mijia_service 投递）
    INTENT_VOICE_EVT,              // payload = voice_ui_evt_t，payload2 = 参数，generation = 本地代际
    INTENT_MOOD,                   // text = 中文 mood 标签，payload = valence*100，payload2 = arousal*100
} intent_type_t;

typedef struct {
    intent_type_t type;
    int payload;
    int payload2;        // 第二整数负载：进度=总时长(s)，封面=版本号
    uint32_t generation; // 设备命令绑定快照代际
    char text[64];       // 仅 INTENT_AIRPLAY_META 等携带字符串的意图使用
} intent_t;

/*---------------- UI 事件（路由器 → LVGL 任务上下文） ----------------*/
typedef enum {
    UI_EVT_STATE = 0,    // arg1 = ui_state_t：三页与全局小脸状态动画
    UI_EVT_MUSIC_PLAYING,// arg1 = bool：播放状态
    UI_EVT_RMS,          // arg1 = 0..100：真实麦克风音量 → 聆听音量条
    UI_EVT_TOAST,        // text：底部浮出 2s 自消
    UI_EVT_ALERT_SHOW,   // 告警弹窗（黑色遮罩 + 深色卡片）
    UI_EVT_ALERT_HIDE,
    UI_EVT_CHAT_ADD_AI,  // text：AI 气泡（左对齐深灰白字）
    UI_EVT_CHAT_ADD_ME,  // text：我的气泡（右对齐灰）
    UI_EVT_NAV,          // arg1 = 页号
    UI_EVT_VOLUME,       // arg1 = 0..100：音乐页与快捷面板音量同步
    UI_EVT_BRIGHTNESS,   // arg1 = 10..100：快捷面板亮度同步
    UI_EVT_AUTO_BRIGHTNESS, // arg1 = 0/1：快捷控制页自动亮度开关同步
    UI_EVT_MUSIC_NEXT,   // 曲名横向滑动动画 + 进度清零
    UI_EVT_MUSIC_PREV,   // 上一首（反向滑动）；本地演示用
    UI_EVT_WRAP_TEST,    // arg1 = 1 首页→末页 / 0 末页→首页（HMI_UI_STRESS 回归用）
    UI_EVT_DEVICE_SPIN,  // arg1 = 设备序号：开关变菊花
    UI_EVT_DEVICE_ACK,   // arg1 = 设备序号：模拟回执到达，翻转状态
    UI_EVT_DEVICE_RESULT,// arg1 = 1 done / 0 error，text = 错误/提示（米家真实回执）
    UI_EVT_HOME_MODEL,   // 仅内部：模型代际变化，LVGL 任务复制最新快照
    UI_EVT_RIPPLE,       // 聊天页绿色唤醒波纹
    /* 网络 / 时钟 */
    UI_EVT_NET_STATE,    // arg1 = 0 离线 / 1 在线（拿到 IP）；text = "SSID|IP"
    UI_EVT_TIME_SYNCED,  // arg1 = 1：假时钟切真实时间
    /* AirPlay */
    UI_EVT_AIRPLAY,      // arg1 = 0/1：会话开始/结束（音乐页来源状态）
    UI_EVT_MUSIC_META,   // text：远端曲名（覆盖假曲名）
    UI_EVT_MUSIC_PROGRESS, // arg1 = 位置(s)，arg2 = 总时长(s)：真实进度校正
    UI_EVT_MUSIC_ARTWORK,  // arg1 = lv_img_dsc_t*（已解码 RGB565，LVGL 任务里接管并显示）
    UI_EVT_AUTO_ROTATE,    // arg1 = 0/1：快捷页「自动旋转」开关同步
    UI_EVT_DISPLAY_ROTATION, // arg1 = 0/180：当前显示方向同步
    UI_EVT_ORIENT_CALIBRATED, // arg1 = 1：校准成功（更新"已校准"提示）
    UI_EVT_OUTPUT_RMS,   // arg1 = 0..100：扬声器输出包络 → 嘴型/说话弧
    UI_EVT_MUSIC_PCM,    // arg1 = 4×8bit 频段包络，arg2 = 总输出音量
    UI_EVT_EMOTION,      // text = emotion/mood（arg1/arg2 = valence/arousal×100）；单列覆盖队列，新事件替换旧事件
    UI_EVT_SUBTITLE,     // text = 一行短句（字幕开关默认关闭）
    UI_EVT_ACTIVITY,     // 唤醒/拿起等活动：退出屏保并重置 30s 计时
    UI_EVT_DISPLAY_OFF,  // arg1 = 1 熄屏 / 0 恢复：同步门控 GIF、脸部和频谱定时器
    UI_EVT_VOICE_FAILED, // text = 语音失败原因：压暗宠物 + 短时原因 + Toast
} ui_evt_type_t;

typedef struct {
    ui_evt_type_t type;
    int arg1;
    int arg2;            // 第二整数负载（进度=总时长，封面=版本号）
    char text[64];       // TOAST / 气泡文本
} ui_evt_t;

/* 初始化两条队列（不依赖 LVGL，可在 UI 创建前调用） */
void intent_bus_init(void);

/* 外设/路由器侧：投意图（中断里用 intent_post_isr） */
bool intent_post(intent_type_t type, int payload);
bool intent_post_isr(intent_type_t type, int payload);

/* 带字符串负载的意图（曲名等） */
bool intent_post_text(intent_type_t type, int payload, const char *text);

/* 内部：同时带两个整数与可选字符串 */
bool intent_post2_text(intent_type_t type, int payload, int payload2, const char *text);

/* 带两个整数负载的意图（进度：位置/时长） */
bool intent_post2(intent_type_t type, int payload, int payload2);

/* 语音链路事件：带本地代际（迟到事件由路由器丢弃） */
bool intent_post_voice(int type, int payload, int payload2, uint32_t generation,
                       const char *text);

/* 设备命令：slot + desired + 快照 generation（只在 publish 接受后 pending） */
bool intent_post_device_set(int slot, bool desired, uint32_t generation);

/* 服务任务 → LVGL：模型代际变化（深度 1 覆盖，只丢中间态不丢最新态） */
bool ui_model_notify(uint32_t generation);

/* 路由器（mainTask）侧：取意图 */
bool intent_receive(intent_t *out, TickType_t timeout);

/* 路由器侧：投 UI 事件（线程安全；由 LVGL 任务里的定时器 drain） */
bool ui_post_evt(ui_evt_type_t type, int arg1, const char *text);

/* 带两个整数负载的 UI 事件（进度：位置/时长；封面：指针/版本） */
bool ui_post_evt2(ui_evt_type_t type, int arg1, int arg2, const char *text);

/* UI 建好后调用：创建 drain 定时器（此后 ui_evt 才会被执行） */
void ui_intent_start_drain(void);

#ifdef __cplusplus
}
#endif
