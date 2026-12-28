#ifndef ZHI_EYE_AGENT_AGENT_APP_H
#define ZHI_EYE_AGENT_AGENT_APP_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "agent/audio_codec.h"
#include "agent/conversation_backend.h"
#include "agent/voice_activity.h"
#include "agent/wake_word.h"
#include "config/app_config.h"
#include "display/display_model.h"
#include "hal/hal_audio.h"
#include "hal/hal_camera.h"
#include "hal/hal_gpio_led.h"
#include "hal/hal_motor.h"
#include "hal/hal_servo.h"
#include "hal/hal_net.h"
#include "hal/hal_nod_servo.h"
#include "mcp/mcp_server.h"
#include "ota/ota_client.h"

namespace zhi {
namespace agent {

struct AppConfig;  // 见文件底部定义

// 设备状态机(半双工)。
enum class DeviceState {
    kIdle = 0,        // 待机
    kListening = 1,   // 听取用户说话（上传音频）。
    kSpeaking = 2,    // 播放服务器语音（忽略或进行 VAD 上传）。
};

// 小智对话 Agent：连接服务器，使用 HAL 音频设备运行基础半双工对话循环。
class XiaozhiApp {
public:
    explicit XiaozhiApp(std::unique_ptr<ConversationBackend> backend = nullptr,
                        display::DisplayModel* display_model = nullptr);
    ~XiaozhiApp();

    // 显示层只通过这个无阻塞入口发送触摸命令；实际操作在 Agent 命令线程执行。
    void SetDisplayModel(display::DisplayModel* display_model);
    void PostUiCommand(display::UiCommand command);
    void SpeakActivationCode(const std::string& code);  // Echo-Mate port

    // 供按键、唤醒词或外部 VAD 触发用户打断。成功表示调用时处于 SPEAKING。
    bool InterruptSpeaking();

    // 启动：连接、完成 hello 握手并进入待机。阻塞运行事件循环直到断开或退出。
    // 成功连接返回 0，失败返回负数错误码。
    int Start(const AppConfig& config);
    int Start(const std::string& url, const std::string& token, const std::string& device_id,
              const std::string& client_id);

    DeviceState state() const { return state_.load(); }

private:
    friend struct AppRegression;
    void HandleJson(const std::string& type, const std::string& json);
    void HandleAudio(AudioStreamPacket&& packet);

    // 对话状态切换
    void EnterIdle();
    bool EnterListening();
    void EnterSpeaking();
    void OnChannelOpened();
    bool ConfigureAudio(const AppConfig& cfg);

    // 解析服务器配置：显式 URL 直连；默认官方 URL 走动态码绑定或会话复用。
    // 返回 true 表示已拿到可用 URL 和内部会话凭据。
    bool ResolveServerConfig(AppConfig* cfg);

    // 初始化 MCP 服务端：注册工具并连接协议回调。
    void SetupMcp();
    // 打开 JC2804 摇头串口和 GPIO 点头舵机，由 UI 开关统一控制。
    void ConfigureHeadServo();
    // 打开底盘直流电机 HAL；失败时保持主服务可用但不注册 MCP 工具。
    void ConfigureMotor();
    void RegisterHeadServoTools();
    void RegisterMotorTools();
    void PublishServoState();
    void PublishCameraState(const std::string& status);
    void RefreshCameraOptions(bool reopen = true);
    bool PersistRuntimeSettings();
    // 初始化可选的外部状态 LED；没有配置有效 GPIO 时保持完全禁用。
    void ConfigureVoiceLed();
    void SetVoiceLedPattern(hal::GpioLedPattern pattern);

    // 上行麦克风采集线程（听/说半双工）。
    void CaptureLoop();
    // 播放线程：网络收包只做解码和入队，避免 AudioSink 阻塞 WebSocket 控制帧。
    void PlaybackLoop();
    void FlushPlayback();
    void SetOutputVolume(int percent, bool unmute);
    void SetOutputMuted(bool muted);
    // MCP 工作线程，避免工具执行阻塞 WebSocket 收包线程。
    void McpLoop();
    void UiLoop();
    void HandleUiCommand(display::UiCommand command);
    void HandleWifiStatus(const hal::WifiControllerStatus& status);
    bool InterruptSpeakingForEpoch(uint64_t expected_epoch, bool enforce_epoch);
    bool RemoveLocalBinding();
    void ClearConversationFlags();
    void ClearWakeSession();
    // 唤醒请求通过 wake_cv_ 通知；所有谓词更新都必须使用 wake_mutex_，避免
    // 生产者在等待谓词检查和条件变量进入睡眠之间发送通知。
    void RequestWake();
    void ClearWakeRequest();
    // 在唤醒 Start() 等待前，先在 wake_mutex_ 下发布关闭请求。
    void RequestShutdown();
    void FailWakeSession(const char* reason);
    void TryStartListeningAfterWakeGreeting();
    void TryStartFollowupListening();
    void EndConversation();

    hal::AudioDevice* audio_;
    std::unique_ptr<ConversationBackend> backend_;
    bool backend_injected_ = false;
    display::DisplayModel* display_model_ = nullptr;
    OpusCodec codec_;  // 上下行音频编解码（Opus）
    BargeInConfig barge_in_config_;
    WakeWordConfig wake_word_config_;
    EnergyVad vad_;
    std::unique_ptr<WakeWordDetector> wake_word_detector_;
    std::unique_ptr<hal::CameraDevice> camera_;
    std::unique_ptr<hal::GpioLed> voice_led_;
    std::unique_ptr<hal::HeadServo> head_servo_;
    std::unique_ptr<hal::NodServo> nod_servo_;
    std::unique_ptr<hal::MotorManager> motor_;
    std::unique_ptr<hal::WifiController> wifi_controller_;
    std::string last_head_motion_emotion_;
    int64_t last_head_motion_ms_ = 0;
    ota::RuntimeSettings runtime_settings_;
    std::atomic<bool> servo_enabled_{false};
    std::atomic<bool> servo_available_{false};
    std::atomic<bool> nod_servo_available_{false};
    std::vector<hal::CameraMode> camera_modes_;
    size_t camera_mode_index_ = 0;
    std::mutex camera_mutex_;
    std::string camera_active_key_;
    std::atomic<bool> camera_reopen_requested_{false};
    mcp::McpServer mcp_;  // 设备能力(MCP)暴露给云端
    std::vector<int16_t> decode_pcm_;
    std::string device_id_;  // 供 MCP 工具读取
    std::string client_id_;
    std::chrono::steady_clock::time_point start_time_{std::chrono::steady_clock::now()};
    std::mutex state_mutex_;
    std::atomic<DeviceState> state_{DeviceState::kIdle};
    // 用单调递增的代数管理采集所有权。每次逻辑状态重置都会使正在进行的 HAL
    // 读取失效，即使读取完成前状态又回到了同一个枚举值。
    std::atomic<uint64_t> state_epoch_{0};
    std::atomic<bool> stop_capture_{false};
    std::atomic<bool> stop_playback_{false};
    std::atomic<bool> stop_mcp_{false};
    std::atomic<bool> shutdown_requested_{false};
    std::atomic<bool> wake_requested_{false};
    // 由检测器设置，直到连接收到 hello 并发送 listen/detect 通知。
    std::atomic<bool> wake_pending_{false};
    std::atomic<bool> wake_session_failed_{false};
    std::atomic<bool> wake_channel_opened_{false};
    // 检测器唤醒需要等待服务器欢迎 TTS。只有收到其 stop 事件且本地播放排空后，
    // 才发送 listen/start。
    std::atomic<bool> wake_greeting_pending_{false};
    std::atomic<bool> wake_start_pending_{false};
    // 一轮回复结束后等待本地 TTS 队列排空，再自动发送下一轮 listen/start。
    std::atomic<bool> followup_listen_pending_{false};
    std::atomic<int64_t> wake_greeting_deadline_ms_{0};
    // 本地检测器静音期间保持麦克风运行。这样可以在启动和会话结束后排空
    // ALSA/arecord 数据，避免旧采样或扬声器尾音被识别为新唤醒。
    std::atomic<int64_t> wake_detector_suppressed_until_ms_{0};
    // 每次进入 IDLE 时设置。CaptureLoop 只在对应的抑制窗口结束后消费它，
    // 然后在重新接受 PCM 前立即重置检测器。
    std::atomic<bool> wake_detector_reset_pending_{false};
    std::atomic<bool> wake_detector_armed_once_{false};
    std::mutex wake_detector_mutex_;
    std::atomic<bool> conversation_active_{false};
    std::mutex audio_output_mutex_;
    std::mutex audio_sink_mutex_;
    std::atomic<bool> playback_active_{false};
    std::atomic<int> output_volume_percent_{AUDIO_OUTPUT_VOLUME};
    std::atomic<bool> output_muted_{false};
    std::condition_variable playback_cv_;
    std::deque<std::vector<int16_t>> playback_queue_;
    std::mutex wake_mutex_;
    std::condition_variable wake_cv_;
    std::mutex mcp_mutex_;
    std::condition_variable mcp_cv_;
    std::deque<std::string> mcp_queue_;

    // 后台线程
    std::unique_ptr<std::thread> capture_thread_;
    std::unique_ptr<std::thread> playback_thread_;
    std::unique_ptr<std::thread> mcp_thread_;
    std::atomic<bool> stop_ui_{false};
    std::mutex ui_mutex_;
    std::condition_variable ui_cv_;
    std::deque<display::UiCommand> ui_queue_;
    std::unique_ptr<std::thread> ui_thread_;
    std::mutex network_state_mutex_;
    hal::NetworkStatus observed_network_;
    bool observed_network_initialized_ = false;
    std::atomic<uint64_t> network_generation_{0};
};

// 从环境变量/命令行读取配置(见 docs/guide.md)。
struct AppConfig {
    std::string url;                   // 后端服务地址（内部解析结果）
    std::string token;                 // 绑定后由服务端返回，非用户配置项
    std::string device_id;             // 自动取系统 MAC
    std::string client_id;             // 自动取系统 hostname
    bool url_explicit = false;         // 用户是否显式指定 URL
    std::string audio_device;          // 音频设备标识，交给具体 HAL
    int output_volume_percent = AUDIO_OUTPUT_VOLUME;
    bool output_muted = false;
    BargeInConfig barge_in;
    WakeWordConfig wake_word;
};

AppConfig AppConfigFromEnv();

}  // namespace agent
}  // namespace zhi

#endif  // ZHI_EYE_AGENT_AGENT_APP_H
