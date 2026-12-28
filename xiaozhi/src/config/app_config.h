#ifndef ZHI_EYE_CONFIG_APP_CONFIG_H
#define ZHI_EYE_CONFIG_APP_CONFIG_H

// =============================================================================
// 编译期配置（编译头，不是独立运行文件）。
// 修改这里的宏，重新编译即生效 —— 方便固定/调整默认值又随时可改。
// =============================================================================

// ---------------- 小智服务器 ----------------
// 官方 WebSocket 地址。未显式设置 URL 时先走官方 OTA 动态码绑定，
// 绑定结果保存到本地会话文件；这个地址作为官方服务固定默认值。
#define XIAOZHI_DEFAULT_URL "wss://api.tenclass.net/xiaozhi/v1/"
// 二进制协议版本：2 / 3 / 0。参考 xiaozhi-esp32。
#define XIAOZHI_BINARY_VERSION 3

// ---------------- OTA / 绑定 ----------------
// OTA 服务器地址（用于 CheckVersion() 和激活），与 xiaozhi-esp32 相同。
#define XIAOZHI_OTA_URL "https://api.tenclass.net/xiaozhi/ota/"
// 运行目录（相对或绝对）：存放绑定会话、设备密钥等状态文件。
// 嵌入式板端固定使用持久化分区。
#define XIAOZHI_CONFIG_DIR "/root/zhibot"
// 令牌/服务器配置持久化文件（在 CONFIG_DIR 下）。
#define XIAOZHI_TOKEN_FILE "xiaozhi_token.json"
#define XIAOZHI_SETTINGS_FILE "settings.json" // UI 音量、静音、摄像头和电机设置
// 设备密钥（序列号）持久化文件（在 CONFIG_DIR 下），首次启动时自动生成。
#define DEVICE_SECRET_FILE "device_secret"

// ---------------- 音频 ----------------
#define AUDIO_DEVICE      "plughw:0,0" // ALSA 设备名；按板端声卡调整
#define AUDIO_SAMPLE_RATE 16000
#define AUDIO_CHANNELS    1
#define AUDIO_BITS        16
#define AUDIO_FRAME_MS    60   // Opus 每帧时长（5/10/20/40/60）。
#define AUDIO_OUTPUT_VOLUME 70 // 首次运行的软件播放音量（0..100），之后由 UI 设置覆盖。

// ---------------- 摄像头 ----------------
// RV1106 和其他 Linux 目标统一使用 V4L2。设备和分辨率由 UI 从驱动能力中枚举；
// 程序优先保留原生 JPEG，避免板端软件转码。
#define CAMERA_ENABLE      0   // Echo-Mate port: camera disabled
#ifndef CAMERA_V4L2_CAPTURE_SKIP_FRAMES
#define CAMERA_V4L2_CAPTURE_SKIP_FRAMES 3
#endif
// 小智官方视觉接口要求上传图像。无依赖的 PPM 回退仅允许私有接口显式启用。
#define CAMERA_ALLOW_PPM_UPLOAD 0
#define CAMERA_MAX_UPLOAD_BYTES (4 * 1024 * 1024)

// ---------------- 交互行为 ----------------
// Echo-Mate port: 在 IDLE 期间使用本地能量 VAD 做持续人声唤醒。
// 它不是神经网络关键词识别；当前效果是“说话即唤醒”。phrase 仍发给官方
// 服务器作为唤醒事件文本，因此保留服务器侧常用的“你好小智”。
#define WAKE_WORD_ENABLED 1
#define WAKE_WORD_ENGINE  "vad"
#define WAKE_WORD_PHRASE  "你好小智"
#define WAKE_WORD_SERIAL_DEVICE "/dev/ttyS3"
#define WAKE_WORD_SERIAL_BAUD 9600
#define WAKE_WORD_FRAME_MS 20
// 启用本地唤醒前忽略麦克风启动噪声以及扬声器/ALSA 尾音瞬态。
// 单位为毫秒；运行时环境变量可覆盖这些值以适配具体板卡。
#define WAKE_WORD_WARMUP_MS 1000
#define WAKE_WORD_REARM_COOLDOWN_MS 2000
// 本地 VAD 触发参数。触发展示的时间略长于 300ms，可明显降低敲击/短噪声
// 引起误唤醒；阈值可在板端用环境变量微调。
#define WAKE_WORD_VAD_THRESHOLD 600
#define WAKE_WORD_VAD_START_MS 320
#define WAKE_WORD_VAD_RELEASE_MS 240

// ---------------- 语音打断 ----------------
#define BARGE_IN_ENABLED  0
#define BARGE_IN_THRESHOLD 1200
#define BARGE_IN_START_FRAMES 2
#define BARGE_IN_RELEASE_FRAMES 8
#define BARGE_IN_FRAME_MS 20

// ---------------- 外部状态 LED ----------------
// 默认不导出 GPIO。确认 Luckfox Pico Ultra 的实际排针 GPIO 编号和电平后，
// 可用 XIAOZHI_LED_ENABLED=1 与 XIAOZHI_LED_GPIO 配置启用。
#define STATUS_LED_ENABLED 0
#define STATUS_LED_GPIO -1
#define STATUS_LED_ACTIVE_LOW 0
#define STATUS_LED_SYSFS_ROOT "/sys/class/gpio"
#define STATUS_LED_SLOW_BLINK_MS 700
#define STATUS_LED_FAST_BLINK_MS 180

// ---------------- 显示 ----------------
// 支持的唯一面板尺寸。界面按这个尺寸排布，打开显示时校验 framebuffer；
// 对不上宁可打开失败也不会按别的分辨率启动。
#define DISPLAY_WIDTH       320  // Echo-Mate port: ST7789 320x240
#define DISPLAY_HEIGHT      240
// framebuffer 编号，运行时可用 XIAOZHI_FB_DEVICE 覆盖。
#define DISPLAY_FB_DEVICE_ID 0
#define DISPLAY_ENABLED 1
#define DISPLAY_TOUCH_DEVICE "/dev/input/event0"
// LVGL 部分刷新缓冲区。双缓冲减少渲染等待，较大的连续区域可降低 framebuffer
// flush 回调次数；默认使用半屏缓冲，和 Luckfox 的 fbdev 示例一致。
#define DISPLAY_DRAW_BUFFER_LINES 120
// framebuffer flush 默认通过后台 worker 提交，允许 LVGL 在传输上一块区域时渲染下一块。
// worker 目前使用 CPU memcpy；未来可在同一 SubmitFlush 接口内接入 RGA/DMA-BUF。
#ifndef DISPLAY_ASYNC_FLUSH
#define DISPLAY_ASYNC_FLUSH 1
#endif
// LVGL 始终使用普通内存中的部分刷新缓冲，避免直接写低缓存 framebuffer 映射。
// 完整 Noto Sans SC 会在构建时固定到当前默认字重、优化并嵌入程序。
// 表情 SVG 作为源文件/文档资源保留，PNG 会在编译过程中自动转换为内置数组。
// 程序运行时直接从内置数组显示，不依赖外部表情文件。

// Echo-Mate port: WiFi managed by board SDK (S99start_echo_defconfig),
// disable ZhiBot WifiController to avoid touching wpa_supplicant.
#define WIFI_CONTROLLER_ENABLED 0

// Echo-Mate port: WiFi managed by board SDK, disable ZhiBot WifiController.
#define WIFI_CONTROLLER_ENABLED 0

#endif  // ZHI_EYE_CONFIG_APP_CONFIG_H
