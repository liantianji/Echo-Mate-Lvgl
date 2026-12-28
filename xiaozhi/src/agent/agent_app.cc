#include "agent/agent_app.h"

#include <algorithm>
#include <cstddef>
#include <cerrno>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>
#include <sys/wait.h>
#include <climits>
#include <cstdio>
#include <map>
#include <limits>
#include <stdexcept>
#include <thread>
#include <unistd.h>

#include <cJSON.h>

#include "config/app_config.h"
#include "display/emotion_profile.h"
#include "hal/hal_camera.h"
#include "hal/hal_log.h"
#include "hal/hal_net.h"
#include "hal/hal_servo.h"
#include "hal/hal_system.h"
#include "ota/http_client.h"

#define TAG "app"

namespace zhi {
namespace agent {

namespace {

// opus 上行编码缓冲上限(单帧 opus 最大 ~1275 字节)。
constexpr size_t kOpusFrameMax = 4000;
// 播放队列只保留少量音频，优先保证控制帧和打断延迟，不无限积压。
constexpr size_t kMaxPlaybackPackets = 8;
// 服务端收到 listen/detect 后应很快下发欢迎语音；避免异常服务让设备
// 永久停在“等待欢迎语音”状态。
constexpr int kWakeGreetingTimeoutMs = 15000;
constexpr int kMaxWakeDetectorDelayMs = 60000;
constexpr size_t kMaxVisionQuestionBytes = 4096;

bool IsJsonInteger(const cJSON* value) {
    if (!cJSON_IsNumber(value) || !std::isfinite(value->valuedouble)) return false;
    if (std::floor(value->valuedouble) != value->valuedouble) return false;
    return value->valuedouble >= static_cast<double>(std::numeric_limits<int>::lowest()) &&
           value->valuedouble <= static_cast<double>(std::numeric_limits<int>::max());
}

int64_t MonotonicMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int ClampWakeDetectorDelay(int value) {
    return std::max(0, std::min(kMaxWakeDetectorDelayMs, value));
}

const char* NodScriptPath() {
    const char* configured = std::getenv("XIAOZHI_NOD_SCRIPT");
    return configured && *configured ? configured : "/root/test.py";
}

bool RunNodScript(const std::vector<int>& angles) {
    const char* configured_python = std::getenv("XIAOZHI_PYTHON");
    const std::string python =
        configured_python && *configured_python ? configured_python : "/usr/bin/python3";
    const std::string script = NodScriptPath();
    if (::access(script.c_str(), R_OK) != 0) return false;

    std::vector<std::string> arguments{python, script};
    for (int angle : angles) arguments.push_back(std::to_string(angle));
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1);
    for (std::string& argument : arguments) argv.push_back(argument.data());
    argv.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        ::execv(python.c_str(), argv.data());
        _exit(127);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool IsHttpUrl(const std::string& url) {
    return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
}

bool IsSafeMimeType(const std::string& mime) {
    if (mime.empty()) return false;
    for (unsigned char c : mime) {
        if (std::isalnum(c) || c == '/' || c == '-' || c == '+' || c == '.') continue;
        return false;
    }
    return mime.find('/') != std::string::npos;
}

// MCP 工具调用结果沿用小智官方服务的文本内容结构。视觉服务响应仍以文本
// 保存，因为它本身可能是包含模型解释内容的 JSON 文档。
std::string McpTextResult(const std::string& text, bool is_error = false) {
    cJSON* result = cJSON_CreateObject();
    cJSON* content = cJSON_CreateArray();
    cJSON* item = cJSON_CreateObject();
    if (!result || !content || !item) {
        cJSON_Delete(result);
        cJSON_Delete(content);
        cJSON_Delete(item);
        return "{\"content\":[{\"type\":\"text\",\"text\":\"\"}],\"isError\":true}";
    }
    cJSON_AddStringToObject(item, "type", "text");
    cJSON_AddStringToObject(item, "text", text.c_str());
    cJSON_AddItemToArray(content, item);
    cJSON_AddItemToObject(result, "content", content);
    cJSON_AddBoolToObject(result, "isError", is_error);
    char* raw = cJSON_PrintUnformatted(result);
    std::string output = raw ? raw : "{\"content\":[],\"isError\":true}";
    cJSON_free(raw);
    cJSON_Delete(result);
    return output;
}

void AppendMultipartText(std::string* body, const std::string& boundary, const char* name,
                         const std::string& value) {
    body->append("--").append(boundary).append("\r\n");
    body->append("Content-Disposition: form-data; name=\"").append(name).append("\"\r\n\r\n");
    body->append(value).append("\r\n");
}

void AppendMultipartImage(std::string* body, const std::string& boundary,
                          const std::string& filename, const std::string& mime,
                          const std::string& image) {
    body->append("--").append(boundary).append("\r\n");
    body->append("Content-Disposition: form-data; name=\"file\"; filename=\"")
        .append(filename)
        .append("\"\r\n");
    body->append("Content-Type: ").append(mime).append("\r\n\r\n");
    body->append(image).append("\r\n");
}

std::string OtaMacAddress(const std::string& device_id) {
    if (device_id.size() != 12) return device_id;
    std::string mac;
    mac.reserve(17);
    for (size_t i = 0; i < device_id.size(); i += 2) {
        if (!mac.empty()) mac += ':';
        mac += device_id.substr(i, 2);
    }
    for (char& c : mac) c = (char)std::tolower((unsigned char)c);
    return mac;
}

std::string BuildOtaSystemInfo(const AppConfig& cfg) {
    cJSON* root = cJSON_CreateObject();
    if (!root) return {};
    cJSON_AddNumberToObject(root, "version", 2);
    cJSON_AddStringToObject(root, "language", "zh-CN");
    cJSON_AddNumberToObject(root, "flash_size", 0);
    cJSON_AddNumberToObject(root, "minimum_free_heap_size", 0);
    cJSON_AddStringToObject(root, "mac_address", OtaMacAddress(cfg.device_id).c_str());
    cJSON_AddStringToObject(root, "uuid", cfg.client_id.c_str());
    cJSON_AddStringToObject(root, "chip_model_name", "rv1106");
    cJSON_AddStringToObject(root, "firmware_version", "1.0.0");
    cJSON* board = cJSON_AddObjectToObject(root, "board");
    if (board) {
        cJSON_AddStringToObject(board, "type", "echo-mate");
        cJSON_AddStringToObject(board, "name", "Echo-Mate RV1106");
        cJSON_AddStringToObject(board, "version", "1.0.0");
        cJSON_AddStringToObject(board, "mac_address", OtaMacAddress(cfg.device_id).c_str());
        cJSON_AddStringToObject(board, "ssid", "");
    }
    cJSON* app = cJSON_AddObjectToObject(root, "application");
    if (app) {
        cJSON_AddStringToObject(app, "name", "ZhiBot");
        cJSON_AddStringToObject(app, "version", "1.0.0");
    }
    char* text = cJSON_PrintUnformatted(root);
    std::string result = text ? text : "";
    cJSON_free(text);
    cJSON_Delete(root);
    return result;
}

}  // namespace

XiaozhiApp::XiaozhiApp(std::unique_ptr<ConversationBackend> backend,
                       display::DisplayModel* display_model)
    : audio_(hal::CreateAudioDevice()),
      backend_(std::move(backend)),
      backend_injected_(backend_ != nullptr),
      display_model_(display_model) {}

void XiaozhiApp::SetDisplayModel(display::DisplayModel* display_model) {
    display_model_ = display_model;
}

// Echo-Mate port: speak the binding code with local pre-recorded clips
// (bind_prefix + digits + bind_suffix, 16kHz mono PCM in XIAOZHI_CONFIG_DIR/audio).
// Synchronous on the OTA thread: cannot race the audio open after binding.
void XiaozhiApp::SpeakActivationCode(const std::string& code) {
    static std::string last_spoken;
    if (code.empty() || code == last_spoken) return;
    last_spoken = code;
    ZI_LOGI(TAG, "bind-code speech: start code=%s", code.c_str());

    // Always try a private device first: the app audio device may exist but
    // not be opened yet during binding (sink exists but is unconfigured).
    hal::AudioDevice* dev = hal::CreateAudioDevice();
    bool own_device = true;
    hal::AudioFormat fmt;
    fmt.sample_rate = AUDIO_SAMPLE_RATE;
    fmt.channels = AUDIO_CHANNELS;
    fmt.bits = AUDIO_BITS;
    if (!dev->Open(fmt, AUDIO_DEVICE)) {
        delete dev;
        dev = audio_;  // fall back to the app device (re-bind while running)
        own_device = false;
        if (!dev || !dev->sink()) {
            ZI_LOGW(TAG, "bind-code speech: no usable audio device");
            return;
        }
    }
    auto play_clip = [&](const std::string& name) {
        const std::string path = std::string(XIAOZHI_CONFIG_DIR) + "/audio/" + name + ".pcm";
        std::ifstream f(path, std::ios::binary);
        if (!f) {
            ZI_LOGW(TAG, "bind-code speech: missing %s", path.c_str());
            return;
        }
        std::vector<uint8_t> buf((std::istreambuf_iterator<char>(f)),
                                 std::istreambuf_iterator<char>());
        const bool ok = !buf.empty() && dev->sink()->Play(buf.data(), buf.size());
        ZI_LOGI(TAG, "bind-code speech: clip %s bytes=%zu ok=%d", name.c_str(), buf.size(), ok ? 1 : 0);
    };
    play_clip("bind_prefix");
    for (char c : code) {
        if (c >= '0' && c <= '9') play_clip(std::string("bind_") + c);
    }
    play_clip("bind_suffix");
    if (own_device) {
        dev->Close();
        delete dev;
    }
    ZI_LOGI(TAG, "bind-code speech: done");
}

void XiaozhiApp::PostUiCommand(display::UiCommand command) {
    {
        std::lock_guard<std::mutex> lock(ui_mutex_);
        if (ui_queue_.size() >= 16) ui_queue_.pop_front();
        ui_queue_.push_back(command);
    }
    ui_cv_.notify_one();
}

XiaozhiApp::~XiaozhiApp() {
    RequestShutdown();
    if (wifi_controller_) wifi_controller_->Stop();
    stop_capture_ = true;
    stop_playback_ = true;
    stop_mcp_ = true;
    stop_ui_ = true;
    if (backend_) backend_->Close();
    if (audio_ && audio_->source()) audio_->source()->Interrupt();
    {
        std::lock_guard<std::mutex> lock(mcp_mutex_);
        mcp_queue_.clear();
    }
    {
        std::lock_guard<std::mutex> lock(audio_output_mutex_);
        playback_queue_.clear();
    }
    mcp_cv_.notify_all();
    ui_cv_.notify_all();
    playback_cv_.notify_all();
    if (capture_thread_ && capture_thread_->joinable()) capture_thread_->join();
    if (playback_thread_ && playback_thread_->joinable()) playback_thread_->join();
    if (audio_ && audio_->sink()) FlushPlayback();
    if (mcp_thread_ && mcp_thread_->joinable()) mcp_thread_->join();
    if (ui_thread_ && ui_thread_->joinable()) ui_thread_->join();
    nod_servo_.reset();
    head_servo_.reset();
    voice_led_.reset();
    motor_.reset();
    camera_.reset();
    if (audio_) {
        audio_->Close();
        delete audio_;
    }
}

void XiaozhiApp::EnterIdle() {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    state_.store(DeviceState::kIdle, std::memory_order_release);
    state_epoch_.fetch_add(1, std::memory_order_release);
    followup_listen_pending_.store(false, std::memory_order_release);
    if (display_model_) {
        display_model_->SetState(display::UiState::kIdle, "READY");
        display_model_->SetEmotion("neutral");
    }
    SetVoiceLedPattern(hal::GpioLedPattern::kOff);
    FlushPlayback();
    vad_.Reset();
    // 已完成的本地会话从干净的检测器状态开始。建立传输连接期间保留待处理的
    // 检测器唤醒请求。
    if (wake_word_detector_ && !wake_pending_ && !wake_greeting_pending_ &&
        !conversation_active_) {
        // 首次启用只需等待采集链路稳定。后续回到闲置状态通常紧跟已完成或已
        // 中止的会话，此时扬声器尾音和 ALSA 重启瞬态最容易造成误唤醒。
        // 这段时间继续读取并丢弃 PCM（由 CaptureLoop 完成），避免管道积压旧音频。
        const bool first_arm = !wake_detector_armed_once_.exchange(true);
        const int delay_ms = ClampWakeDetectorDelay(
            first_arm ? wake_word_config_.warmup_ms : wake_word_config_.rearm_cooldown_ms);
        wake_detector_suppressed_until_ms_.store(
            MonotonicMillis() + delay_ms, std::memory_order_release);
        // 只有当前静音窗口内的 PCM 消耗完后才重置。进入 IDLE 时立即重置会让
        // 模型刚好捕获本应由该保护窗口丢弃的瞬态噪声。
        wake_detector_reset_pending_.store(true, std::memory_order_release);
        ZI_LOGI(TAG, "语音唤醒检测器%s，持续 %dms",
                first_arm ? "预热" : "重新启用冷却", delay_ms);
    }
    if (audio_ && audio_->source()) {
        if (wake_word_detector_) audio_->source()->Start();
        else audio_->source()->Stop();
    }
    if (wake_word_detector_ && (!capture_thread_ || !capture_thread_->joinable())) {
        stop_capture_ = false;
        capture_thread_.reset(new std::thread([this] { CaptureLoop(); }));
    }
    ZI_LOGI(TAG, "状态切换为闲置（语音唤醒=%s）", wake_word_detector_ ? "开启" : "关闭");
}

void XiaozhiApp::ClearConversationFlags() {
    // 请求只消费一次。正常关闭后若仍保留该标志，会唤醒外层 Start() 循环并
    // 建立一次未经请求的连接。
    ClearWakeRequest();
    wake_pending_ = false;
    wake_session_failed_ = false;
    wake_greeting_pending_ = false;
    wake_start_pending_ = false;
    followup_listen_pending_ = false;
    wake_greeting_deadline_ms_ = 0;
}

void XiaozhiApp::ClearWakeSession() {
    ClearConversationFlags();
    wake_channel_opened_ = false;
}

void XiaozhiApp::RequestWake() {
    // 谓词更新和条件变量等待必须使用同一把互斥锁。仅使用原子谓词时，
    // notify_one() 仍可能恰好发生在等待线程检查谓词和进入睡眠之间。
    {
        std::lock_guard<std::mutex> lock(wake_mutex_);
        wake_requested_.store(true, std::memory_order_release);
    }
    wake_cv_.notify_one();
}

void XiaozhiApp::ClearWakeRequest() {
    std::lock_guard<std::mutex> lock(wake_mutex_);
    wake_requested_.store(false, std::memory_order_release);
}

void XiaozhiApp::EndConversation() {
    const DeviceState state = state_.load(std::memory_order_acquire);
    if (state != DeviceState::kListening && state != DeviceState::kSpeaking)
        return;

    {
        std::lock_guard<std::mutex> state_lock(state_mutex_);
        // 正常结束只清理本轮对话，保留已完成 hello 的传输连接，使下一次点击
        // 可以立即发送 listen/start，不必等待当前 WebSocket 超时重连。
        ClearConversationFlags();
        conversation_active_ = false;
        if (display_model_) display_model_->EndChatSession();
    }
    EnterIdle();
    if (backend_ && state == DeviceState::kSpeaking) backend_->SendAbortSpeaking();
    if (backend_) backend_->SendStopListening();
    if (wake_word_detector_ && backend_) backend_->Close();
    ZI_LOGI(TAG, "当前对话已结束并返回闲置状态");
}

void XiaozhiApp::RequestShutdown() {
    {
        // 谓词更新和条件变量等待必须使用同一把互斥锁，否则通知可能恰好发生
        // 在等待谓词检查和进入睡眠之间。
        std::lock_guard<std::mutex> lock(wake_mutex_);
        shutdown_requested_.store(true, std::memory_order_release);
    }
    wake_cv_.notify_all();
    // UI 退出可能在 backend_->Run() 等待服务器数据时到来。只设置关闭标志
    // 不能中断阻塞中的 WebSocket 读线程，必须主动断开当前传输连接。
    if (backend_) {
        ZI_LOGI(TAG, "关闭请求已发出，断开当前小智连接");
        backend_->Close();
    }
}

void XiaozhiApp::FailWakeSession(const char* reason) {
    ZI_LOGW(TAG, "本地语音唤醒会话已中止：%s", reason ? reason : "未知原因");
    // 保留失败标志，直到 Start() 观察到它并回到本地唤醒等待。其他唤醒状态
    // 可以立即丢弃。
    {
        // 保持与检测器接受结果及正常清理路径相同的加锁顺序
        // （state_mutex_ -> wake_mutex_）。若在这里反过来加锁，失败清理期间
        // 并发到来的检测器结果可能造成死锁。
        std::lock_guard<std::mutex> state_lock(state_mutex_);
        wake_session_failed_ = true;
        wake_channel_opened_ = false;
        ClearWakeRequest();
        wake_pending_ = false;
        wake_greeting_pending_ = false;
        wake_start_pending_ = false;
        followup_listen_pending_ = false;
        wake_greeting_deadline_ms_ = 0;
        conversation_active_ = false;
        if (display_model_) display_model_->EndChatSession();
    }
    // 即使调用方在命令失败后已经将原子状态回滚为 IDLE，也始终重新进入闲置。
    // EnterIdle() 会统一刷新 UI 状态并重启本地检测器/采集源。
    EnterIdle();
    if (backend_) backend_->Close();
    wake_cv_.notify_all();
}

bool XiaozhiApp::EnterListening() {
    std::unique_lock<std::mutex> state_lock(state_mutex_);
    DeviceState previous = state_.load();
    if (previous == DeviceState::kListening) return true;
    if (previous == DeviceState::kSpeaking) FlushPlayback();
    wake_greeting_pending_ = false;
    wake_start_pending_ = false;
    followup_listen_pending_ = false;
    wake_greeting_deadline_ms_ = 0;
    if (!backend_ || !backend_->SendStartListening()) {
        ZI_LOGE(TAG, "发送 listen/start 失败");
        state_lock.unlock();
        EnterIdle();
        return false;
    }
    // 只有发送 listen/start 控制帧后才发布 LISTENING 状态。这样可以避免采集
    // 线程在状态切换时竞争读取，并在服务器收到回合开始命令前上传 PCM。
    state_.store(DeviceState::kListening, std::memory_order_release);
    state_epoch_.fetch_add(1, std::memory_order_release);
    if (display_model_) display_model_->SetState(display::UiState::kListening, "LISTENING");
    SetVoiceLedPattern(hal::GpioLedPattern::kBlinkSlow);
    ZI_LOGI(TAG, "状态切换为聆听中");
    if (audio_ && audio_->source()) audio_->source()->Start();
    if (!capture_thread_ || !capture_thread_->joinable()) {
        stop_capture_ = false;
        capture_thread_.reset(new std::thread([this] { CaptureLoop(); }));
    }
    return true;
}

void XiaozhiApp::OnChannelOpened() {
    if (display_model_) {
        display_model_->SetNetworkOnline(true);
        const hal::NetworkStatus network = hal::GetNetworkStatus();
        display_model_->SetNetworkDetails(network.interface_name, network.ip_address,
                                           network.ssid, network.signal_percent);
        display_model_->SetBound(true);
    }
    if (backend_) {
        auto remote = backend_->remote_audio();
        // Opus 解码器的采样率是 PCM 输出采样率，并不必等于比特流侧标称采样率。
        // 当前 AudioDevice 输入/输出共用一个格式，因此在本地设备采样率解码，避免误速播放。
        if (!codec_.Init(AUDIO_SAMPLE_RATE, audio_->format().sample_rate, AUDIO_CHANNELS,
                         AUDIO_FRAME_MS)) {
            ZI_LOGE(TAG, "本地音频格式不受支持：%dHz", audio_->format().sample_rate);
            if (wake_word_detector_ && (wake_pending_ || conversation_active_)) {
                FailWakeSession("本地音频格式不受支持");
            } else {
                EnterIdle();
                if (backend_) backend_->Close();
            }
            return;
        }
        ZI_LOGI(TAG, "会话=%s 远端=%dHz/%dms PCM 输出=%dHz", backend_->session_id().c_str(),
                remote.sample_rate, remote.frame_duration, codec_.decode_sample_rate());
    }
    // 手动模式下设备闲置时传输连接可以保持在线，只有 UI 唤醒命令才应发送
    // listen/start。无界面调用方没有触摸事件，因此保留原有的主动连接行为。
    // 由检测器控制的会话在唤醒失败/中止后绝不能退回无界面的主动聆听。
    // 没有显示屏时没有 UI 模型来维持传输闲置，因此同样使用检测器作为门控，
    // 等待下一次本地唤醒。
    if (!conversation_active_ && (display_model_ || wake_word_detector_)) {
        EnterIdle();
        wake_channel_opened_ = true;
        return;
    }

    // 本地检测器唤醒是一个两阶段会话：先用文本唤醒事件通知服务器，播放服务端
    // 欢迎语音，然后才进入聆听。此阶段不会保留或上传麦克风 PCM。
    if (wake_word_detector_ && conversation_active_ && wake_pending_) {
        if (!backend_) {
            FailWakeSession("唤醒通知缺少对话后台");
            return;
        }
        wake_greeting_pending_ = true;
        wake_start_pending_ = false;
        wake_greeting_deadline_ms_ =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count() +
            kWakeGreetingTimeoutMs;
        EnterSpeaking();
        if (!backend_->SendWakeWordDetected(wake_word_config_.phrase)) {
            FailWakeSession("发送 listen/detect 失败");
            return;
        }
        wake_pending_ = false;
        ZI_LOGI(TAG, "已发送唤醒通知，等待服务器欢迎语音");
        wake_channel_opened_ = true;
        return;
    }
    // 手动触摸唤醒使用普通聆听流程，不发送模拟的 listen/detect 事件。
    if (!EnterListening()) {
        FailWakeSession("发送 listen/start 失败");
        return;
    }
    wake_channel_opened_ = true;
}

void XiaozhiApp::EnterSpeaking() {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    followup_listen_pending_.store(false, std::memory_order_release);
    state_.store(DeviceState::kSpeaking, std::memory_order_release);
    state_epoch_.fetch_add(1, std::memory_order_release);
    if (display_model_) display_model_->SetState(display::UiState::kSpeaking, "SPEAKING");
    SetVoiceLedPattern(hal::GpioLedPattern::kOn);
    vad_.Reset();
    if (audio_ && audio_->source()) {
        // 不要让语音打断中断服务器最初的欢迎语音。检测器唤醒采用先播放欢迎语音、
        // 再开始说话的交互方式。
        if (barge_in_config_.enabled && !wake_greeting_pending_) audio_->source()->Start();
        else audio_->source()->Stop();
    }
    ZI_LOGI(TAG, "状态切换为说话中（打断=%s）", barge_in_config_.enabled ? "开启" : "关闭");
}

bool XiaozhiApp::InterruptSpeaking() {
    return InterruptSpeakingForEpoch(0, false);
}

bool XiaozhiApp::InterruptSpeakingForEpoch(uint64_t expected_epoch, bool enforce_epoch) {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    if (enforce_epoch && state_epoch_.load(std::memory_order_acquire) != expected_epoch) return false;
    DeviceState expected = DeviceState::kSpeaking;
    if (!state_.compare_exchange_strong(expected, DeviceState::kListening)) return false;
    state_epoch_.fetch_add(1, std::memory_order_release);

    wake_greeting_pending_ = false;
    wake_start_pending_ = false;
    followup_listen_pending_ = false;
    wake_greeting_deadline_ms_ = 0;
    FlushPlayback();
    if (audio_ && audio_->source()) audio_->source()->Start();
    bool abort_ok = backend_ && backend_->SendAbortSpeaking();
    bool listen_ok = backend_ && backend_->SendStartListening();
    ZI_LOGI(TAG, "语音已打断（音量等级=%d）", vad_.last_level());
    return abort_ok && listen_ok;
}

void XiaozhiApp::FlushPlayback() {
    {
        std::lock_guard<std::mutex> lock(audio_output_mutex_);
        playback_queue_.clear();
    }
    if (!audio_ || !audio_->sink()) return;
    // Interrupt 在 sink 正被 Play 占用时也必须可调用，真实设备可用 poll/shutdown 实现。
    audio_->sink()->Interrupt();
    std::lock_guard<std::mutex> lock(audio_sink_mutex_);
    audio_->sink()->Flush();
}

void XiaozhiApp::TryStartListeningAfterWakeGreeting() {
    if (!wake_greeting_pending_ || !wake_start_pending_) return;

    // tts/stop 可能在最后一个解码包仍位于本地队列中（或正在由 AudioSink
    // 消费）时到达。等两层都排空后再发送 listen/start，避免截断欢迎语音。
    {
        std::lock_guard<std::mutex> lock(audio_output_mutex_);
        if (playback_active_ || !playback_queue_.empty()) return;
    }

    bool expected = true;
    if (!wake_start_pending_.compare_exchange_strong(expected, false)) return;
    if (!wake_greeting_pending_.exchange(false)) return;
    wake_greeting_deadline_ms_ = 0;

    if (shutdown_requested_) return;
    if (!conversation_active_ || state_.load() != DeviceState::kSpeaking) {
        FailWakeSession("欢迎语音结束时没有活动会话");
        return;
    }
    ZI_LOGI(TAG, "欢迎语音播放完成，开始聆听对话");
    if (!EnterListening()) {
        FailWakeSession("欢迎语音后发送 listen/start 失败");
    }
}

void XiaozhiApp::TryStartFollowupListening() {
    if (!followup_listen_pending_.load(std::memory_order_acquire)) return;

    // tts/stop 可能早于最后一个音频包播放完成。等本地队列与 AudioSink 都排空，
    // 避免下一轮 listen/start 截断回复尾音。
    {
        std::lock_guard<std::mutex> lock(audio_output_mutex_);
        if (playback_active_ || !playback_queue_.empty()) return;
    }

    bool expected = true;
    if (!followup_listen_pending_.compare_exchange_strong(expected, false)) return;
    if (shutdown_requested_) return;
    if (!conversation_active_ || state_.load() != DeviceState::kSpeaking) return;

    ZI_LOGI(TAG, "回复播放完成，继续聆听下一轮");
    if (!EnterListening()) {
        FailWakeSession("连续对话发送 listen/start 失败");
    }
}

void XiaozhiApp::PlaybackLoop() {
    ZI_LOGI(TAG, "播放线程已启动");
    while (!stop_playback_ && !shutdown_requested_) {
        std::vector<int16_t> pcm;
        {
            std::unique_lock<std::mutex> lock(audio_output_mutex_);
            playback_cv_.wait(lock, [this] {
                return stop_playback_ || shutdown_requested_ || !playback_queue_.empty();
            });
            if (stop_playback_ || shutdown_requested_) break;
            pcm = std::move(playback_queue_.front());
            playback_queue_.pop_front();
            // 释放队列锁前先标记数据包正在播放，避免 tts/stop 在 pop() 与实际
            // AudioSink::Play 调用之间观察到空队列。
            playback_active_ = true;
        }
        if (state_.load() != DeviceState::kSpeaking || pcm.empty() || !audio_ || !audio_->sink()) {
            playback_active_ = false;
            TryStartListeningAfterWakeGreeting();
            TryStartFollowupListening();
            continue;
        }
        // 音量完全由原 DeskBot LVGL 的 ALSA 硬件混音器控制，这里保持 PCM 直通，
        // 避免再叠加一层 Xiaozhi 软件音量。
        {
            std::lock_guard<std::mutex> lock(audio_sink_mutex_);
            if (state_.load() == DeviceState::kSpeaking) {
                audio_->sink()->Play(reinterpret_cast<const uint8_t*>(pcm.data()),
                                     pcm.size() * sizeof(int16_t));
            }
        }
        playback_active_ = false;
        TryStartListeningAfterWakeGreeting();
        TryStartFollowupListening();
    }
    playback_active_ = false;
    TryStartListeningAfterWakeGreeting();
    TryStartFollowupListening();
    ZI_LOGI(TAG, "播放线程已退出");
}

void XiaozhiApp::SetOutputVolume(int percent, bool unmute) {
    percent = std::max(0, std::min(100, percent));
    const int previous_volume = output_volume_percent_.load(std::memory_order_relaxed);
    const bool previous_muted = output_muted_.load(std::memory_order_relaxed);
    output_volume_percent_.store(percent, std::memory_order_relaxed);
    if (unmute) output_muted_.store(false, std::memory_order_relaxed);
    if (percent == 0 && audio_ && audio_->sink()) audio_->sink()->Interrupt();
    if (display_model_) {
        display_model_->SetError("");
        display_model_->SetVolumePercent(percent);
        display_model_->SetVolumeMuted(output_muted_.load(std::memory_order_relaxed));
    }
    const bool changed = previous_volume != percent ||
                         previous_muted != output_muted_.load(std::memory_order_relaxed);
    if (changed) {
        runtime_settings_.volume_percent = percent;
        runtime_settings_.muted = output_muted_.load(std::memory_order_relaxed);
        if (!PersistRuntimeSettings()) {
            ZI_LOGW(TAG, "保存音量设置失败：%s", XIAOZHI_CONFIG_DIR);
        }
    }
    ZI_LOGD(TAG, "软件播放音量=%d%%", percent);
}

void XiaozhiApp::SetOutputMuted(bool muted) {
    const bool previous_muted = output_muted_.load(std::memory_order_relaxed);
    output_muted_.store(muted, std::memory_order_relaxed);
    if (muted && audio_ && audio_->sink()) audio_->sink()->Interrupt();
    if (display_model_) {
        display_model_->SetError("");
        display_model_->SetVolumePercent(
            output_volume_percent_.load(std::memory_order_relaxed));
        display_model_->SetVolumeMuted(muted);
    }
    if (previous_muted != muted) {
        runtime_settings_.volume_percent =
            output_volume_percent_.load(std::memory_order_relaxed);
        runtime_settings_.muted = muted;
        if (!PersistRuntimeSettings()) {
            ZI_LOGW(TAG, "保存静音设置失败：%s", XIAOZHI_CONFIG_DIR);
        }
    }
    ZI_LOGI(TAG, "软件播放静音=%s", muted ? "开启" : "关闭");
}

void XiaozhiApp::HandleAudio(AudioStreamPacket&& packet) {
    // 打断后可能仍有在途 TTS 帧，必须丢弃，不能再次进入扬声器。
    if (state_.load() != DeviceState::kSpeaking) return;
    ZI_LOGD(TAG, "音频包：采样率=%dHz 帧长=%dms 时间戳=%u 字节数=%zu", packet.sample_rate,
            packet.frame_duration, packet.timestamp, packet.payload.size());
    if (!audio_ || !audio_->sink() || !codec_.ready()) return;

    int max_samples = OpusCodec::MaxFrameSamples(codec_.decode_sample_rate());
    if (decode_pcm_.size() < (size_t)max_samples * AUDIO_CHANNELS) {
        decode_pcm_.resize((size_t)max_samples * AUDIO_CHANNELS);
    }
    int nsamp = codec_.Decode(packet.payload.data(), (int)packet.payload.size(), decode_pcm_.data(),
                              max_samples);
    if (nsamp < 0) {
        ZI_LOGW(TAG, "Opus 解码失败，返回码=%d", nsamp);
        return;
    }
    if (nsamp > 0 && state_.load() == DeviceState::kSpeaking) {
        std::vector<int16_t> pcm(decode_pcm_.begin(), decode_pcm_.begin() +
                                                     (size_t)nsamp * AUDIO_CHANNELS);
        {
            std::lock_guard<std::mutex> lock(audio_output_mutex_);
            if (state_.load() != DeviceState::kSpeaking) return;
            if (playback_queue_.size() >= kMaxPlaybackPackets) {
                playback_queue_.pop_front();
                ZI_LOGW(TAG, "播放队列已满，丢弃最早的 TTS 音频包");
            }
            playback_queue_.push_back(std::move(pcm));
        }
        playback_cv_.notify_one();
    }
}

void XiaozhiApp::HandleJson(const std::string& type, const std::string& json) {
    cJSON* root = cJSON_Parse(json.c_str());
    if (!root) {
        ZI_LOGW(TAG, "后台 JSON 无效，类型=%s", type.c_str());
        return;
    }
    const cJSON* state = cJSON_GetObjectItem(root, "state");
    const cJSON* text = cJSON_GetObjectItem(root, "text");

    if (type == "tts") {
        if (cJSON_IsString(state)) {
            if (strcmp(state->valuestring, "start") == 0) {
                if (conversation_active_.load(std::memory_order_acquire)) {
                    EnterSpeaking();
                } else {
                    ZI_LOGW(TAG, "忽略已结束对话的在途 TTS");
                }
            } else if (strcmp(state->valuestring, "stop") == 0) {
                if (wake_greeting_pending_) {
                    // 第一次 TTS stop 属于唤醒确认，而不是用户回合。只有本地播放
                    // 排空后才开始聆听（TryStart... 可能会将操作交给播放线程）。
                    wake_start_pending_ = true;
                    TryStartListeningAfterWakeGreeting();
                } else if (state_.load() == DeviceState::kSpeaking) {
                    if (wake_word_detector_) {
                        // 本地 VAD 只负责第一次唤醒；回复结束后保持会话并自动进入
                        // 下一轮聆听，直到用户点击“结束”或连接异常。
                        followup_listen_pending_.store(true, std::memory_order_release);
                        TryStartFollowupListening();
                    } else {
                        EnterListening();
                    }
                }
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                if (cJSON_IsString(text) && conversation_active_.load(std::memory_order_acquire)) {
                    ZI_LOGI(TAG, "TTS：%s", text->valuestring);
                    if (display_model_) {
                        display_model_->SetTranscript(text->valuestring);
                        display_model_->AppendChat("assistant", text->valuestring);
                    }
                }
            }
        }
    } else if (type == "stt") {
        if (!conversation_active_.load(std::memory_order_acquire)) {
            ZI_LOGW(TAG, "忽略已结束对话的在途 STT");
        } else if (cJSON_IsString(text)) {
            ZI_LOGI(TAG, "STT：%s", text->valuestring);
            if (display_model_) {
                display_model_->SetState(display::UiState::kThinking, "THINKING");
                display_model_->SetTranscript(text->valuestring);
                display_model_->AppendChat("user", text->valuestring);
                const std::string requested = display::RequestedEmotion(text->valuestring);
                if (!requested.empty()) display_model_->SetEmotion(requested, 5000);
            }
            SetVoiceLedPattern(hal::GpioLedPattern::kBlinkFast);
        }
    } else if (type == "llm") {
        const cJSON* emotion = cJSON_GetObjectItem(root, "emotion");
        if (cJSON_IsString(emotion)) {
            ZI_LOGI(TAG, "情绪=%s", emotion->valuestring);
            const std::string canonical = display::CanonicalEmotion(emotion->valuestring);
            if (display_model_) display_model_->SetEmotion(canonical);
            if (head_servo_ && display::EmotionRequiresHeadShake(canonical)) {
                const int64_t now_ms = MonotonicMillis();
                // 如果后台针对同一条响应重复发送 llm 更新，避免重复排队相同动作。
                if (canonical != last_head_motion_emotion_ ||
                    now_ms - last_head_motion_ms_ >= 2500) {
                    if (head_servo_->QueueEmotion(canonical)) {
                        last_head_motion_emotion_ = canonical;
                        last_head_motion_ms_ = now_ms;
                    }
                }
            }
        }
    } else if (type == "system") {
        const cJSON* cmd = cJSON_GetObjectItem(root, "command");
        if (cJSON_IsString(cmd)) ZI_LOGI(TAG, "系统命令=%s", cmd->valuestring);
    } else if (type == "alert") {
        const cJSON* message = cJSON_GetObjectItem(root, "message");
        if (!cJSON_IsString(message)) message = cJSON_GetObjectItem(root, "text");
        if (!cJSON_IsString(message)) message = cJSON_GetObjectItem(root, "content");
        ZI_LOGW(TAG, "服务器提醒：%s；JSON=%s",
                cJSON_IsString(message) ? message->valuestring : "",
                json.c_str());
        SetVoiceLedPattern(hal::GpioLedPattern::kBlinkFast);
        if (display_model_) {
            display_model_->SetError(cJSON_IsString(message) && message->valuestring &&
                                     message->valuestring[0]
                                         ? message->valuestring
                                         : "SERVER ALERT");
        }
    } else {
        ZI_LOGW(TAG, "未知 JSON 类型=%s", type.c_str());
    }
    cJSON_Delete(root);
}

// 采集线程：IDLE 时只运行本地检测器；LISTENING 时编码上传；SPEAKING
// 时可选持续采集并做本地 VAD 打断。唤醒后的欢迎阶段不采集、不缓存 PCM。
void XiaozhiApp::CaptureLoop() {
    ZI_LOGI(TAG, "采集线程已启动（Opus）");
    const int frame_samples = codec_.frame_samples();
    const int channels = codec_.channels();
    const size_t sample_stride = (size_t)channels * sizeof(int16_t);
    const size_t frame_sample_count = (size_t)frame_samples * channels;
    const size_t frame_bytes = frame_sample_count * sizeof(int16_t);
    std::vector<uint8_t> pcm(frame_bytes);
    std::vector<uint8_t> opus(kOpusFrameMax);
    AudioStreamPacket pkt;
    pkt.sample_rate = codec_.encode_sample_rate();
    pkt.frame_duration = AUDIO_FRAME_MS;
    pkt.payload.reserve(kOpusFrameMax);
    size_t filled = 0;
    uint64_t capture_frame_count = 0;
    uint64_t frame_epoch = state_epoch_.load(std::memory_order_acquire);

    auto ReadStateSnapshot = [&](DeviceState* out_state, uint64_t* out_epoch) {
        // 所有状态切换路径都在同一把互斥锁下发布状态和代数。在这把锁下
        // 获取快照，可以避免观察到两个原子变量之间短暂的写入窗口。
        std::lock_guard<std::mutex> lock(state_mutex_);
        *out_state = state_.load(std::memory_order_acquire);
        *out_epoch = state_epoch_.load(std::memory_order_acquire);
    };

    auto SendPcmFrame = [&](const int16_t* samples, uint64_t expected_epoch) -> bool {
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (state_.load(std::memory_order_acquire) != DeviceState::kListening ||
                state_epoch_.load(std::memory_order_acquire) != expected_epoch)
                return true;
        }
        pkt.timestamp = static_cast<uint32_t>(capture_frame_count * AUDIO_FRAME_MS);
        ++capture_frame_count;
        int nenc = codec_.Encode(samples, frame_samples, opus.data(), (int)opus.size());
        if (nenc < 0) {
            ZI_LOGE(TAG, "Opus 编码失败，返回码=%d", nenc);
            return true;
        }
        if (nenc == 0) return true;
        pkt.payload.assign(opus.begin(), opus.begin() + nenc);
        // Opus 编码期间可能发生状态切换。不要将该帧归入新状态，例如不要把
        // listen/start 之前因点击 UI 采集到的音频上传出去。
        // 将最终归属检查和传输写入放在状态临界区内。检查与 SendAudio 之间
        // 不允许插入状态切换，因此音频帧不会上传到更新后的状态。
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (state_.load(std::memory_order_acquire) != DeviceState::kListening ||
            state_epoch_.load(std::memory_order_acquire) != expected_epoch)
            return true;
        return backend_ && backend_->SendAudio(pkt);
    };

    while (!stop_capture_ && !shutdown_requested_) {
        const int64_t greeting_deadline = wake_greeting_deadline_ms_.load();
        if (wake_greeting_pending_ && greeting_deadline > 0) {
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count();
            if (now_ms >= greeting_deadline) {
                FailWakeSession("服务器欢迎语音超时");
                continue;
            }
        }

        DeviceState state;
        uint64_t current_epoch;
        ReadStateSnapshot(&state, &current_epoch);
        if (filled != 0 && frame_epoch != current_epoch) {
            // 所有未完成的帧都属于上一代状态。
            filled = 0;
        }
        if (filled == 0) frame_epoch = current_epoch;
        const bool detector_idle = state == DeviceState::kIdle && wake_word_detector_ &&
                                   !conversation_active_ && !wake_pending_;
        const bool barge_capture = state == DeviceState::kSpeaking &&
                                   barge_in_config_.enabled && !wake_greeting_pending_;
        if (state != DeviceState::kListening && !barge_capture && !detector_idle) {
            filled = 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        if (!audio_ || !audio_->source()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        const size_t detector_bytes = wake_word_detector_
                                           ? (size_t)wake_word_config_.sample_rate *
                                                 wake_word_config_.frame_ms / 1000 * sample_stride
                                           : 0;
        const size_t vad_bytes = barge_in_config_.enabled
                                      ? (size_t)vad_.frame_samples() * sample_stride
                                      : 0;
        const size_t event_bytes = detector_bytes > vad_bytes ? detector_bytes : vad_bytes;
        // 在可能阻塞的 HAL 读取前立即记录状态代数。之后同时比较状态和代数，
        // 也能捕获快速的状态往返（例如 LISTENING -> SPEAKING -> LISTENING）。
        DeviceState read_state;
        uint64_t read_epoch;
        ReadStateSnapshot(&read_state, &read_epoch);
        if (filled != 0 && frame_epoch != read_epoch) {
            // 循环快照与读取之间发生了状态变化，已有的部分帧不能与这段数据合并。
            filled = 0;
            frame_epoch = read_epoch;
            continue;
        }
        if (filled == 0) frame_epoch = read_epoch;
        const size_t request = event_bytes > 0 && event_bytes < frame_bytes - filled
                                   ? event_bytes
                                   : frame_bytes - filled;
        size_t got = 0;
        if (!audio_->source()->Read(pcm.data() + filled, request, &got) || got == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        if (got > request || got % sample_stride != 0 || filled % sample_stride != 0) {
            ZI_LOGW(TAG, "丢弃未对齐的音频读取：实际=%zu 请求=%zu", got, request);
            filled = 0;
            continue;
        }

        // 阻塞中的 HAL 读取可能跨越状态切换（Read() 休眠时可能到达欢迎语音或
        // UI 命令）。在判断数据属于检测器、VAD 还是实时 Opus 上传前重新采样
        // 状态和代数。在边界处丢弃正在读取的数据；在后续 listen/start 命令前，
        // 唤醒阶段的音频会被有意丢弃。
        DeviceState post_state;
        uint64_t post_epoch;
        ReadStateSnapshot(&post_state, &post_epoch);
        if (post_state != read_state || post_epoch != read_epoch) {
            filled = 0;
            frame_epoch = post_epoch;
            continue;
        }
        state = post_state;
        const int16_t* chunk = reinterpret_cast<const int16_t*>(pcm.data() + filled);
        const int chunk_samples = (int)(got / sample_stride);
        // Read() 后重新计算。输入读取可能跨越 IDLE -> LISTENING 切换，边界前
        // 采集的数据不能因为上一次循环恰好处于闲置状态就发送给本地检测器。
        const bool post_detector_idle = state == DeviceState::kIdle && wake_word_detector_ &&
                                        !conversation_active_ && !wake_pending_;
        const bool post_detector_armed =
            post_detector_idle && MonotonicMillis() >=
                                      wake_detector_suppressed_until_ms_.load(
                                          std::memory_order_acquire);

        if (chunk_samples > 0 && post_detector_idle && post_detector_armed &&
            wake_detector_reset_pending_.exchange(false, std::memory_order_acq_rel)) {
            // 静音窗口结束后才启用检测器。在第一个被接受的数据块之前立即重置，
            // 可以避免上一会话的检测器状态影响新的启用窗口。
            std::lock_guard<std::mutex> lock(wake_detector_mutex_);
            if (wake_word_detector_) wake_word_detector_->Reset();
        }

        if (chunk_samples > 0 && post_detector_idle && !post_detector_armed) {
            // 预热/重新启用保护：消耗当前 PCM 数据块，但不送入唤醒检测器。
            // 静音期间仍持续排空采集源。
            filled = 0;
            frame_epoch = state_epoch_.load(std::memory_order_acquire);
            continue;
        }

        if (chunk_samples > 0 && post_detector_armed &&
            state_epoch_.load(std::memory_order_acquire) == read_epoch) {
            bool detected = false;
            {
                std::lock_guard<std::mutex> lock(wake_detector_mutex_);
                if (wake_word_detector_) detected = wake_word_detector_->Process(chunk, chunk_samples);
                if (detected) wake_word_detector_->Reset();
            }
            if (detected) {
                bool accepted = false;
                {
                    // 将检测结果接受过程与状态切换串行化。检测器推理本身在锁外
                    // 执行，但如果 UI/网络切换赢得竞争，就丢弃该结果。
                    std::lock_guard<std::mutex> state_lock(state_mutex_);
                    if (state_.load(std::memory_order_acquire) == DeviceState::kIdle &&
                        state_epoch_.load(std::memory_order_acquire) == read_epoch &&
                        !conversation_active_ && !wake_pending_) {
                        wake_pending_ = true;
                        // 在与 wake_pending_ 相同的临界区内发布请求，避免清理流程
                        // 观察到只发布了一半的检测器唤醒状态。
                        RequestWake();
                        // 唤醒词是控制事件，不是用户语音。连接期间及服务器欢迎语音
                        // 播放期间停止采集源，稍后由 EnterListening() 重新启动。
                        if (audio_ && audio_->source()) audio_->source()->Stop();
                        accepted = true;
                    }
                }
                if (accepted) {
                    SetVoiceLedPattern(hal::GpioLedPattern::kBlinkFast);
                    if (display_model_) PostUiCommand(display::UiCommand::kWake);
                    ZI_LOGI(TAG, "检测到唤醒词：%s", wake_word_config_.phrase.c_str());
                }
            }
            filled = 0;
            frame_epoch = state_epoch_.load(std::memory_order_acquire);
            continue;
        }
        if (chunk_samples > 0 && state == DeviceState::kSpeaking && barge_capture &&
            state_epoch_.load(std::memory_order_acquire) == read_epoch &&
            vad_.Process(chunk, chunk_samples)) {
            InterruptSpeakingForEpoch(read_epoch, true);
        }
        if (state == DeviceState::kSpeaking) {
            filled = 0;
            frame_epoch = state_epoch_.load(std::memory_order_acquire);
            continue;
        }

        filled += got;
        if (filled < frame_bytes) continue;
        const uint64_t send_epoch = frame_epoch;
        filled = 0;
        if (!SendPcmFrame(reinterpret_cast<const int16_t*>(pcm.data()), send_epoch)) {
            ZI_LOGE(TAG, "发送音频失败，等待后台重新连接");
            if (wake_word_detector_) FailWakeSession("发送音频失败");
            else {
                EnterIdle();
                if (backend_) backend_->Close();
            }
        }
        frame_epoch = state_epoch_.load(std::memory_order_acquire);
    }
    ZI_LOGI(TAG, "采集线程已退出");
}

// 解析服务器配置：
//   手动模式 -> 用户显式提供 URL，直接连接。
//   官方模式 -> 先复用本地会话文件；没有会话时执行 CheckVersion/动态码绑定流程，
//   绑定成功后将 WebSocket 地址和令牌写入运行目录文件。
// MCP 工具统一在后台串行执行，避免阻塞 WebSocket 收包线程。
void XiaozhiApp::McpLoop() {
    while (true) {
        std::string payload;
        {
            std::unique_lock<std::mutex> lock(mcp_mutex_);
            mcp_cv_.wait(lock, [this] { return stop_mcp_ || !mcp_queue_.empty(); });
            if (stop_mcp_) break;
            payload = std::move(mcp_queue_.front());
            mcp_queue_.pop_front();
        }
        mcp_.HandleJsonRpc(payload);
    }
}

void XiaozhiApp::UiLoop() {
    while (!stop_ui_) {
        display::UiCommand command;
        {
            std::unique_lock<std::mutex> lock(ui_mutex_);
            ui_cv_.wait(lock, [this] { return stop_ui_ || !ui_queue_.empty(); });
            if (stop_ui_) break;
            command = ui_queue_.front();
            ui_queue_.pop_front();
        }
        HandleUiCommand(command);
    }
}

void XiaozhiApp::HandleWifiStatus(const hal::WifiControllerStatus& status) {
    bool link_changed = false;
    hal::NetworkStatus previous;
    {
        std::lock_guard<std::mutex> lock(network_state_mutex_);
        previous = observed_network_;
        link_changed = observed_network_initialized_ &&
                       (previous.online != status.network.online ||
                        previous.interface_name != status.network.interface_name ||
                        previous.ip_address != status.network.ip_address ||
                        previous.ssid != status.network.ssid);
        observed_network_ = status.network;
        observed_network_initialized_ = true;
    }

    if (link_changed) {
        network_generation_.fetch_add(1, std::memory_order_acq_rel);
        // A TCP socket that survived Wi-Fi reassociation is not guaranteed to
        // use the new route. Interrupt it so Start() creates a fresh session.
        if (backend_ && (previous.online || status.network.online || backend_->IsConnected())) {
            ZI_LOGI(TAG, "Wi-Fi 链路变化（%s -> %s），主动重建服务器连接",
                    previous.ssid.empty() ? "未连接" : previous.ssid.c_str(),
                    status.network.ssid.empty() ? "未连接" : status.network.ssid.c_str());
            backend_->Close();
        }
    }

    if (!display_model_) return;
    display_model_->SetWifiEnabled(status.enabled);
    display_model_->SetNetworkOnline(status.network.online);
    display_model_->SetNetworkDetails(status.network.interface_name, status.network.ip_address,
                                       status.network.ssid, status.network.signal_percent);
    display_model_->SetWifiStatus(status.phase, status.error);
}

bool XiaozhiApp::RemoveLocalBinding() {
    const std::string dir = XIAOZHI_CONFIG_DIR;
    // 这里只删除本地会话文件，不向云端或 API 发起请求。
    bool ok = ota::RemoveServerConfig(dir);
    if (display_model_) {
        if (ok) {
            display_model_->SetBound(false);
            display_model_->SetError("");
            display_model_->SetState(display::UiState::kBinding, "RESTART TO BIND");
        } else {
            display_model_->SetError("UNBIND FAILED");
            display_model_->SetState(display::UiState::kError, "UNBIND FAILED");
        }
    }
    if (ok) {
        // 当前 Start() 循环在内存中持有已解析的地址和令牌。本地解除绑定后停止
        // 它，使下一次进程启动必须重新执行 OTA 绑定。
        RequestShutdown();
        if (backend_) backend_->Close();
        if (audio_ && audio_->source()) audio_->source()->Interrupt();
    }
    return ok;
}

void XiaozhiApp::HandleUiCommand(display::UiCommand command) {
    switch (command) {
        case display::UiCommand::kExitApp:
            RequestShutdown();
            break;
        case display::UiCommand::kToggleTheme:
            if (display_model_) display_model_->ToggleTheme();
            break;
        case display::UiCommand::kWake:
            if (state_.load() == DeviceState::kIdle) {
                // 重连循环运行时，闲置的传输连接仍可能属于活动会话。不要把这个
                // 瞬态状态转换成第二个一次性唤醒请求。
                bool accepted = false;
                bool detector_wake_pending = false;
                {
                    // 将会话所有权声明与检测器结果接受、会话清理串行化。这些路径
                    // 在发布新的对话所有者前都使用这把互斥锁。
                    std::lock_guard<std::mutex> state_lock(state_mutex_);
                    if (state_.load(std::memory_order_acquire) == DeviceState::kIdle &&
                        !conversation_active_) {
                        // 保留失败标记，直到 Start() 判断本轮退出原因；这样可以识别
                        // 新请求，同时不丢弃用户的点击。
                        conversation_active_ = true;
                        if (display_model_) display_model_->BeginChatSession();
                        detector_wake_pending = wake_pending_.load(std::memory_order_acquire);
                        accepted = true;
                    }
                }
                if (!accepted) break;
                SetVoiceLedPattern(hal::GpioLedPattern::kBlinkFast);
                if (wake_word_detector_) {
                    // 检测器生成的唤醒已经拥有待处理会话；UI 事件只是共用的 Wake
                    // 信号。服务器 hello 到达前不要发送 listen/start。
                    if (detector_wake_pending) break;
                    if (backend_ && backend_->IsConnected() && wake_channel_opened_) {
                        if (!EnterListening()) FailWakeSession("发送 listen/start 失败");
                    } else {
                        RequestWake();
                    }
                } else if (backend_ && backend_->IsConnected() && wake_channel_opened_) {
                    if (!EnterListening()) {
                        std::lock_guard<std::mutex> state_lock(state_mutex_);
                        conversation_active_ = false;
                        if (display_model_) display_model_->EndChatSession();
                        ZI_LOGW(TAG, "手动发送 listen/start 失败");
                    }
                } else {
                    RequestWake();
                }
            }
            break;
        case display::UiCommand::kEndConversation:
            EndConversation();
            break;
        case display::UiCommand::kOpenSettings:
        case display::UiCommand::kReturnHome:
            // 页面导航由 DisplayModel 负责，Agent 对这些仅涉及 UI 的命令无需执行
            // 阻塞操作。
            break;
        case display::UiCommand::kLocalUnbind:
            RemoveLocalBinding();
            break;
        case display::UiCommand::kVolumeUp:
        case display::UiCommand::kVolumeDown: {
            const int current = output_volume_percent_.load(std::memory_order_relaxed);
            const int next = current + (command == display::UiCommand::kVolumeUp ? 5 : -5);
            SetOutputVolume(next, true);
            break;
        }
        case display::UiCommand::kToggleMute: {
            SetOutputMuted(!output_muted_.load(std::memory_order_relaxed));
            break;
        }
        case display::UiCommand::kSetVolume: {
            int requested = -1;
            if (!display_model_ || !display_model_->TakeVolumeRequest(&requested)) break;
            SetOutputVolume(requested, true);
            break;
        }
        case display::UiCommand::kWifiScan: {
            if (display_model_) display_model_->SetWifiStatus("SCANNING", "");
            std::vector<hal::WifiNetwork> networks;
            std::string error;
            if (!wifi_controller_ || !wifi_controller_->Scan(&networks, &error)) {
                if (display_model_) display_model_->SetWifiStatus("UNAVAILABLE", error);
                break;
            }
            std::vector<display::WifiNetworkSnapshot> snapshot;
            snapshot.reserve(networks.size());
            for (const auto& network : networks) {
                snapshot.push_back({network.ssid, network.signal_percent, network.secure});
            }
            if (display_model_) {
                display_model_->SetWifiNetworks(snapshot);
                display_model_->SetWifiStatus("READY", "");
            }
            break;
        }
        case display::UiCommand::kWifiConnect: {
            std::string ssid;
            std::string password;
            if (!display_model_ || !display_model_->TakeWifiCredentials(&ssid, &password)) {
                if (display_model_) display_model_->SetWifiStatus("ERROR", "SSID REQUIRED");
                break;
            }
            display_model_->SetWifiStatus("CONNECTING", "");
            std::string error;
            if (!wifi_controller_ || !wifi_controller_->Connect(ssid, password, &error)) {
                display_model_->SetWifiStatus("FAILED", error);
                break;
            }
            const hal::NetworkStatus network =
                wifi_controller_ ? wifi_controller_->Status().network : hal::GetNetworkStatus();
            display_model_->SetNetworkOnline(network.online);
            display_model_->SetNetworkDetails(network.interface_name, network.ip_address,
                                               network.ssid.empty() ? ssid : network.ssid,
                                               network.signal_percent);
            display_model_->SetWifiStatus("CONNECTED", "");
            break;
        }
        case display::UiCommand::kWifiToggle: {
            if (!wifi_controller_) {
                if (display_model_) display_model_->SetWifiStatus("UNAVAILABLE", "Wi-Fi 控制器不可用");
                break;
            }
            const bool enable = !wifi_controller_->IsEnabled();
            wifi_controller_->SetEnabled(enable);
            if (display_model_) {
                display_model_->SetWifiEnabled(enable);
                display_model_->SetWifiStatus(enable ? "STARTING" : "DISABLED", "");
            }
            break;
        }
        case display::UiCommand::kCameraRescan:
            RefreshCameraOptions();
            break;
        case display::UiCommand::kCameraNextDevice:
        case display::UiCommand::kCameraNextResolution: {
            hal::CameraMode selected;
            {
                std::lock_guard<std::mutex> lock(camera_mutex_);
                if (camera_modes_.empty()) break;
                if (command == display::UiCommand::kCameraNextDevice) {
                    const std::string current = camera_modes_[camera_mode_index_].device;
                    size_t next = (camera_mode_index_ + 1) % camera_modes_.size();
                    for (size_t offset = 0; offset < camera_modes_.size(); ++offset) {
                        const size_t index = (next + offset) % camera_modes_.size();
                        if (camera_modes_[index].device != current) {
                            next = index;
                            break;
                        }
                    }
                    camera_mode_index_ = next;
                } else {
                    camera_mode_index_ = (camera_mode_index_ + 1) % camera_modes_.size();
                }
                selected = camera_modes_[camera_mode_index_];
            }
            runtime_settings_.camera_device = selected.device;
            runtime_settings_.camera_format = selected.format;
            runtime_settings_.camera_width = selected.width;
            runtime_settings_.camera_height = selected.height;
            camera_reopen_requested_.store(true, std::memory_order_release);
            PublishCameraState("已选择 " + selected.device + " " + selected.format + " " +
                               std::to_string(selected.width) + "x" +
                               std::to_string(selected.height));
            PersistRuntimeSettings();
            break;
        }
        case display::UiCommand::kServoToggle: {
            if (!servo_available_.load(std::memory_order_acquire)) {
                PublishServoState();
                break;
            }
            const bool enable = !servo_enabled_.load(std::memory_order_acquire);
            if (enable) {
                hal::ServoConfig config = hal::ServoConfigFromEnv();
                config.min_angle = runtime_settings_.servo_min_angle;
                config.max_angle = runtime_settings_.servo_max_angle;
                config.start_angle = runtime_settings_.servo_start_angle;
                std::unique_ptr<hal::HeadServo> servo(new hal::HeadServo(config));
                if (!servo->Open()) {
                    servo_available_.store(false, std::memory_order_release);
                    PublishServoState();
                    break;
                }
                head_servo_ = std::move(servo);
                servo_enabled_.store(true, std::memory_order_release);
                RegisterHeadServoTools();
            } else {
                mcp_.UnregisterTool("self.head_servo.shake_head");
                mcp_.UnregisterTool("self.head_servo.set_yaw_angle");
                servo_enabled_.store(false, std::memory_order_release);
                if (head_servo_) {
                    head_servo_->SetAngle(runtime_settings_.servo_start_angle);
                    head_servo_->Close();
                    head_servo_.reset();
                }
            }
            runtime_settings_.servo_enabled = enable;
            PublishServoState();
            PersistRuntimeSettings();
            break;
        }
        case display::UiCommand::kServoMinDown:
        case display::UiCommand::kServoMinUp:
        case display::UiCommand::kServoMaxDown:
        case display::UiCommand::kServoMaxUp:
        case display::UiCommand::kServoStartDown:
        case display::UiCommand::kServoStartUp: {
            int min_angle = runtime_settings_.servo_min_angle;
            int max_angle = runtime_settings_.servo_max_angle;
            int start_angle = runtime_settings_.servo_start_angle;
            if (command == display::UiCommand::kServoMinDown) min_angle -= 5;
            if (command == display::UiCommand::kServoMinUp) min_angle += 5;
            if (command == display::UiCommand::kServoMaxDown) max_angle -= 5;
            if (command == display::UiCommand::kServoMaxUp) max_angle += 5;
            if (command == display::UiCommand::kServoStartDown) start_angle -= 1;
            if (command == display::UiCommand::kServoStartUp) start_angle += 1;
            min_angle = std::max(-360, std::min(max_angle, min_angle));
            max_angle = std::min(360, std::max(min_angle, max_angle));
            start_angle = std::max(min_angle, std::min(max_angle, start_angle));
            runtime_settings_.servo_min_angle = min_angle;
            runtime_settings_.servo_max_angle = max_angle;
            runtime_settings_.servo_start_angle = start_angle;
            if (head_servo_) head_servo_->SetLimits(min_angle, max_angle, start_angle);
            PublishServoState();
            PersistRuntimeSettings();
            break;
        }
    }
}

// 初始化 MCP：注册设备能力工具并连接协议回调。
void XiaozhiApp::SetupMcp() {
    // MCP 消息：下行（工具调用）-> McpServer；上行（结果）-> 后端。
    if (!backend_) return;
    backend_->SetCallbacks({
        [this](const std::string& type, const std::string& json) { HandleJson(type, json); },
        [this](AudioStreamPacket&& p) { HandleAudio(std::move(p)); },
        [this](const std::string& p) {
            bool queued = false;
            {
                std::lock_guard<std::mutex> lock(mcp_mutex_);
                if (mcp_queue_.size() < 4) {
                    mcp_queue_.push_back(p);
                    queued = true;
                }
            }
            if (queued) {
                mcp_cv_.notify_one();
                return;
            }
            // 释放 mcp_mutex_ 后再发送错误：发送方可能执行网络操作，或同步重新
            // 进入回调。
            ZI_LOGW(TAG, "MCP 队列已满，拒绝请求");
            mcp_.RejectJsonRpc(p, "MCP 执行队列已满");
        },
        [this]() { OnChannelOpened(); },
        [this]() {
            EnterIdle();
            if (display_model_) {
                display_model_->SetNetworkOnline(false);
                display_model_->SetState(display::UiState::kOffline, "OFFLINE");
            }
        },
        [this]() {
            if (display_model_) {
                display_model_->SetNetworkOnline(false);
                display_model_->SetState(display::UiState::kOffline, "OFFLINE");
            }
            EnterIdle();
            if (display_model_) display_model_->SetState(display::UiState::kOffline, "OFFLINE");
        },
    });
    mcp_.SetSender([this](const std::string& p) {
        if (backend_) backend_->SendMcpMessage(p);
    });

    // 1）设备状态
    mcp_.RegisterTool(
        "self.get_device_status",
        "获取当前设备状态，包括设备 ID、当前状态、音频采样率、网络可用性和运行时间。如果不清楚设备状态，请先调用此工具。",
        {}, [this](const cJSON*) -> std::string {
            auto now = std::chrono::steady_clock::now();
            long up = (long)std::chrono::duration_cast<std::chrono::seconds>(now - start_time_).count();
            const char* st = state_.load() == DeviceState::kListening   ? "listening"
                             : state_.load() == DeviceState::kSpeaking ? "speaking"
                                                                        : "idle";
            cJSON* r = cJSON_CreateObject();
            cJSON_AddStringToObject(r, "device_id", device_id_.c_str());
            cJSON_AddStringToObject(r, "client_id", client_id_.c_str());
            cJSON_AddStringToObject(r, "state", st);
            cJSON_AddNumberToObject(r, "uptime_seconds", (double)up);
            cJSON_AddNumberToObject(r, "audio_sample_rate", AUDIO_SAMPLE_RATE);
            char* s = cJSON_PrintUnformatted(r);
            std::string out = s ? s : "{}";
            cJSON_free(s);
            cJSON_Delete(r);
            return McpTextResult(out);
        });

    mcp_.RegisterTool(
        "self.display.set_emotion",
        "切换屏幕表情。用户要求自信时用 confident，做鬼脸、吐舌头或调皮时用 silly。"
        "支持 neutral, happy, laughing, loving, confident, silly, sad, angry, surprised, shocked 等表情。",
        {{"emotion", mcp::ArgType::kString, true}},
        [this](const cJSON* args) -> std::string {
            const cJSON* value = cJSON_GetObjectItemCaseSensitive(args, "emotion");
            const std::string emotion = cJSON_IsString(value) ? display::KnownEmotion(value->valuestring) : "";
            if (emotion.empty()) throw std::invalid_argument("未知表情名称");
            if (!display_model_) throw std::runtime_error("显示不可用");
            display_model_->SetEmotion(emotion, 5000);
            return McpTextResult(emotion);
        });

    // 2）摄像头拍照并请求视觉服务解释
    mcp_.RegisterTool(
        "self.camera.take_photo",
        "设备配有摄像头。当用户要求查看某个物体或场景时，使用此工具拍照并解释图像内容。问题应明确说"
        "明需要检查什么。",
        {{"question", mcp::ArgType::kString, true}}, [this](const cJSON* args) -> std::string {
            const cJSON* question_item = args ? cJSON_GetObjectItem(args, "question") : nullptr;
            if (!cJSON_IsString(question_item) || !question_item->valuestring ||
                question_item->valuestring[0] == '\0') {
                throw std::invalid_argument("question 必须是非空字符串");
            }
            const std::string question(question_item->valuestring);
            if (question.size() > kMaxVisionQuestionBytes) {
                throw std::invalid_argument("question 过长");
            }
            std::string photo_path;
            if (display_model_)
                display_model_->SetPhotoStage(display::PhotoStage::kCapturing, "正在打开摄像头");
            try {
                const std::string& vision_url = mcp_.vision_url();
                if (!IsHttpUrl(vision_url)) {
                    throw std::runtime_error("视觉服务地址不可用");
                }

                // 延迟创建摄像头，避免摄像头不可用时阻止音频/UI 启动。
                if (!camera_ ||
                    camera_reopen_requested_.exchange(false, std::memory_order_acq_rel)) {
                    hal::CameraMode selected;
                    bool has_selection = false;
                    {
                        std::lock_guard<std::mutex> lock(camera_mutex_);
                        has_selection = !camera_modes_.empty() &&
                                        camera_mode_index_ < camera_modes_.size();
                        if (has_selection) selected = camera_modes_[camera_mode_index_];
                    }
                    if (!has_selection) {
                        RefreshCameraOptions(false);
                        std::lock_guard<std::mutex> lock(camera_mutex_);
                        has_selection = !camera_modes_.empty() &&
                                        camera_mode_index_ < camera_modes_.size();
                        if (has_selection) selected = camera_modes_[camera_mode_index_];
                    }
                    if (!has_selection) throw std::runtime_error("摄像头不可用");
                    camera_.reset();
                    camera_ = std::unique_ptr<hal::CameraDevice>(
                        hal::CreateCameraDevice(selected));
                    camera_active_key_ = selected.device + "|" + selected.format + "|" +
                                         std::to_string(selected.width) + "x" +
                                         std::to_string(selected.height);
                }
                if (!camera_) throw std::runtime_error("摄像头不可用");

                std::shared_ptr<const std::string> image;
                std::string mime;
                auto check_cancel = [this] {
                    if (stop_mcp_ || shutdown_requested_ ||
                        (display_model_ && display_model_->PhotoCancelled()))
                        throw std::runtime_error("已取消拍照");
                };
                auto capture = [&] {
                    check_cancel();
                    auto next_image = std::make_shared<std::string>();
                    hal::CameraFrame frame;
                    if (!camera_->CaptureFrame(&frame)) {
                        camera_.reset();
                        camera_active_key_.clear();
                        throw std::runtime_error("拍照失败");
                    }
                    check_cancel();
                    if (!frame.jpeg.empty()) {
                        next_image->assign(reinterpret_cast<const char*>(frame.jpeg.data()),
                                           frame.jpeg.size());
                        mime = frame.encoded_mime.empty() ? "image/jpeg" : frame.encoded_mime;
                        if (!IsSafeMimeType(mime)) {
                            throw std::runtime_error("摄像头返回了无效的图像 MIME 类型");
                        }
                    } else {
#if CAMERA_ALLOW_PPM_UPLOAD
                        if (!hal::EncodePpm(frame, next_image.get())) {
                            throw std::runtime_error("摄像头帧不包含可用的图像数据");
                        }
                        mime = "image/x-portable-pixmap";
#else
                throw std::runtime_error(
                    "摄像头未提供原生 JPEG，PPM 上传已禁用");
#endif
                    }
                    if (next_image->empty()) throw std::runtime_error("摄像头图像为空");
                    if (next_image->size() > static_cast<size_t>(CAMERA_MAX_UPLOAD_BYTES)) {
                        throw std::runtime_error("摄像头图像过大");
                    }
                    image = std::move(next_image);
                };

                capture();
                if (display_model_) {
                    if (mime != "image/jpeg")
                        throw std::runtime_error("实时预览需要 JPEG 摄像头画面");
                    display_model_->SetPhotoFrame(image);
                    display_model_->SetPhotoStage(display::PhotoStage::kPreview, "秒后拍照", 3);
                    const uint64_t first_frame = display_model_->Snapshot().photo_frame_id;
                    const auto preview_deadline =
                        std::chrono::steady_clock::now() + std::chrono::seconds(3);
                    while (display_model_->Snapshot().photo_frame_ack < first_frame) {
                        check_cancel();
                        if (std::chrono::steady_clock::now() >= preview_deadline)
                            throw std::runtime_error("摄像头画面无法显示");
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    }
                }

                // Preview frames stay in memory. Start the three-second timer only after
                // the UI has decoded its first frame, then take a fresh frame at the deadline.
                const auto shutter_at = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                while (std::chrono::steady_clock::now() < shutter_at) {
                    const auto next_frame =
                        std::min(shutter_at,
                                 std::chrono::steady_clock::now() + std::chrono::milliseconds(100));
                    while (std::chrono::steady_clock::now() < next_frame) {
                        check_cancel();
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                    if (std::chrono::steady_clock::now() >= shutter_at) break;
                    capture();
                    if (display_model_) {
                        const auto remaining =
                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                shutter_at - std::chrono::steady_clock::now())
                                .count();
                        display_model_->SetPhotoFrame(image);
                        display_model_->SetPhotoStage(
                            display::PhotoStage::kPreview, "秒后拍照",
                            static_cast<int>(std::max<int64_t>(1, (remaining + 999) / 1000)));
                    }
                }
                capture();
                if (display_model_) {
                    display_model_->SetPhotoFrame(image);
                    photo_path = display_model_->StorePhoto(*image, mime, question);
                    if (photo_path.empty())
                        throw std::runtime_error("照片保存失败，请检查存储空间");
                }
                check_cancel();
                if (display_model_)
                    display_model_->SetPhotoStage(display::PhotoStage::kUploading, "正在上传");

                const std::string boundary =
                    "----zhibot-camera-" + std::to_string(MonotonicMillis());
                std::string body;
                body.reserve(question.size() + image->size() + boundary.size() + 512);
                AppendMultipartText(&body, boundary, "question", question);
                AppendMultipartImage(&body, boundary, "camera.jpg", mime, *image);
                body.append("--").append(boundary).append("--\r\n");

                std::map<std::string, std::string> headers;
                headers["Content-Type"] = "multipart/form-data; boundary=" + boundary;
                headers["Device-Id"] = OtaMacAddress(device_id_);
                headers["Client-Id"] = client_id_;
                if (!mcp_.vision_token().empty()) {
                    const std::string& token = mcp_.vision_token();
                    headers["Authorization"] =
                        token.find(' ') == std::string::npos ? "Bearer " + token : token;
                }

                ota::HttpResponse response;
                if (!ota::HttpClient::Post(vision_url, headers, body, &response)) {
                    throw std::runtime_error("向视觉服务上传照片失败");
                }
                if (response.status < 200 || response.status >= 300) {
                    throw std::runtime_error("视觉服务返回 HTTP " +
                                             std::to_string(response.status));
                }
                if (display_model_) {
                    display_model_->FinishPhoto(photo_path, "已上传");
                    display_model_->SetPhotoStage(display::PhotoStage::kDone, "上传完成");
                }
                return McpTextResult(response.body.empty() ? "{}" : response.body);
            } catch (const std::exception& error) {
                if (display_model_) {
                    const bool cancelled =
                        display_model_->PhotoCancelled() || stop_mcp_ || shutdown_requested_;
                    if (!photo_path.empty())
                        display_model_->FinishPhoto(photo_path,
                                                    cancelled ? "已取消上传" : "上传失败");
                    display_model_->SetPhotoStage(
                        cancelled ? display::PhotoStage::kCancelled : display::PhotoStage::kError,
                        error.what());
                }
                throw;
            }
        });

    // 3）JC2804 左右摇头轴绝对角度控制。只有 UI 开关开启时暴露能力。
    RegisterHeadServoTools();

    // 4）底盘电机。MCP 回调不阻塞：HAL 负责软件 PWM 和定时停车。
    RegisterMotorTools();

    // 5）重启
    mcp_.RegisterTool(
        "self.reboot", "重启设备。",
        {},
        [this](const cJSON*) -> std::string {
            RequestShutdown();
            if (backend_) backend_->Close();
            if (audio_ && audio_->source()) audio_->source()->Interrupt();
            return McpTextResult("{\"rebooting\":true}");
        });

    // 所有工具注册完成后再启动执行器，避免连接建立期间立即到达的 tools/list
    // 请求观察到空的工具注册表。
    if (!mcp_thread_) {
        stop_mcp_ = false;
        mcp_thread_.reset(new std::thread([this] { McpLoop(); }));
    }
}

void XiaozhiApp::RegisterHeadServoTools() {
    if (servo_enabled_.load(std::memory_order_acquire) && head_servo_) {
        mcp_.RegisterTool(
            "self.head_servo.shake_head",
            "执行一次左右摇头。使用 UI 设置的启动角度和当前角度范围。需要摇头时优先调用本工具。",
            {},
            [this](const cJSON*) -> std::string {
                if (!servo_enabled_.load(std::memory_order_acquire) || !head_servo_) {
                    throw std::runtime_error("头部电机未启用");
                }
                const hal::ServoConfig config = head_servo_->config();
                const bool accepted = head_servo_->QueueHeadShake(
                    config.min_angle, config.max_angle, config.start_angle, 220);
                return McpTextResult(
                    std::string("{\"min_angle\":") + std::to_string(config.min_angle) +
                    ",\"max_angle\":" + std::to_string(config.max_angle) +
                    ",\"center_angle\":" + std::to_string(config.start_angle) +
                    ",\"accepted\":" + (accepted ? "true" : "false") + "}");
            });
        mcp_.RegisterTool(
            "self.head_servo.set_yaw_angle",
            "设置 JC2804 左右摇头轴的单个绝对角度（单位：度）。范围由 UI 设置。"
            "该工具用于定位；执行完整摇头请调用 self.head_servo.shake_head。该轴不能点头。",
            {{"angle", mcp::ArgType::kInteger, true}},
            [this](const cJSON* args) -> std::string {
                if (!servo_enabled_.load(std::memory_order_acquire) || !head_servo_) {
                    throw std::runtime_error("头部电机未启用");
                }
                const cJSON* angle_item = args ? cJSON_GetObjectItem(args, "angle") : nullptr;
                if (!IsJsonInteger(angle_item)) throw std::invalid_argument("angle 必须是整数");
                const int requested = static_cast<int>(angle_item->valuedouble);
                const hal::ServoConfig config = head_servo_->config();
                const int applied = std::max(config.min_angle,
                                             std::min(config.max_angle, requested));
                const bool accepted = head_servo_->SetAngle(requested);
                return McpTextResult(
                    "{\"requested_angle\":" + std::to_string(requested) +
                    ",\"applied_angle\":" + std::to_string(applied) +
                    ",\"accepted\":" + (accepted ? "true" : "false") + "}");
            });
    }

    if (::access(NodScriptPath(), R_OK) == 0) {
        mcp_.RegisterTool(
            "self.head_servo.nod",
            "直接调用 /root/test.py 默认点头动作 65°、50°、65°，每个角度保持0.5秒，结束后释放GPIO。",
            {},
            [this](const cJSON*) -> std::string {
                if (!RunNodScript({})) throw std::runtime_error("点头脚本执行失败");
                return McpTextResult("{\"angles\":[65,50,65],\"accepted\":true}");
            });
        mcp_.RegisterTool(
            "self.head_servo.set_pitch_angle",
            "调用 /root/test.py 设置点头角度，范围 0..30；脚本维持0.5秒后释放GPIO。",
            {{"angle", mcp::ArgType::kInteger, true}},
            [this](const cJSON* args) -> std::string {
                const cJSON* angle_item = args ? cJSON_GetObjectItem(args, "angle") : nullptr;
                if (!IsJsonInteger(angle_item)) throw std::invalid_argument("angle 必须是整数");
                const int requested = static_cast<int>(angle_item->valuedouble);
                const int applied = std::max(0, std::min(30, requested));
                if (!RunNodScript({applied})) throw std::runtime_error("点头脚本执行失败");
                return McpTextResult("{\"applied_angle\":" + std::to_string(applied) +
                                     ",\"accepted\":true}");
            });
    }
}

void XiaozhiApp::RegisterMotorTools() {
    if (!motor_ || !motor_->IsReady()) return;
    const int max_duration_ms = motor_->config().max_duration_ms;

    mcp_.RegisterTool(
        "self.motor.control",
        "控制双直流电机底盘。action 支持 forward/backward/left/right/stop/brake；"
        "left/right 是原地转向。duty 取 20..100，默认 60。duration_ms 取 50.." +
            std::to_string(max_duration_ms) +
            "，默认 2000；超过上限会被截断，0 也按 2000 处理。超过 duration_ms 自动停车。",
        {
            {"action", mcp::ArgType::kString, true},
            {"target", mcp::ArgType::kString, false},
            {"duty", mcp::ArgType::kInteger, false},
            {"duration_ms", mcp::ArgType::kInteger, false},
        },
        [this, max_duration_ms](const cJSON* args) -> std::string {
            if (!motor_ || !motor_->IsReady()) throw std::runtime_error("底盘电机未启用");
            const cJSON* action_item = args ? cJSON_GetObjectItem(args, "action") : nullptr;
            if (!cJSON_IsString(action_item) || !action_item->valuestring)
                throw std::invalid_argument("action 必须是字符串");
            const std::string action_text = action_item->valuestring;
            const cJSON* target_item = args ? cJSON_GetObjectItem(args, "target") : nullptr;
            const std::string target_text =
                cJSON_IsString(target_item) && target_item->valuestring
                    ? target_item->valuestring
                    : "both";
            if (target_text != "both" && target_text != "left" && target_text != "right")
                throw std::invalid_argument("target 只支持 both/left/right");
            hal::MotorTarget command_target = hal::MotorTarget::kBoth;
            if (target_text == "left") command_target = hal::MotorTarget::kLeft;
            if (target_text == "right") command_target = hal::MotorTarget::kRight;

            const cJSON* duty_item = args ? cJSON_GetObjectItem(args, "duty") : nullptr;
            if (duty_item && !IsJsonInteger(duty_item))
                throw std::invalid_argument("duty 必须是整数");
            int duty = duty_item ? static_cast<int>(duty_item->valuedouble) : 60;
            duty = std::max(20, std::min(100, duty));

            const cJSON* duration_item =
                args ? cJSON_GetObjectItem(args, "duration_ms") : nullptr;
            if (duration_item && !IsJsonInteger(duration_item))
                throw std::invalid_argument("duration_ms 必须是整数");
            int duration_ms =
                duration_item ? static_cast<int>(duration_item->valuedouble) : 2000;
            duration_ms =
                duration_ms <= 0 ? 2000 : std::min(max_duration_ms, std::max(50, duration_ms));

            const bool stop_like = action_text == "stop" || action_text == "brake";
            bool accepted = false;
            if (action_text == "stop") {
                accepted = motor_->StopAll();
            } else if (action_text == "brake") {
                accepted = motor_->Control(hal::MotorTarget::kBoth,
                                           hal::MotorAction::kBrake, 100, duration_ms);
            } else if (action_text == "forward") {
                accepted = motor_->Control(command_target, hal::MotorAction::kForward,
                                           duty, duration_ms);
            } else if (action_text == "backward") {
                accepted = motor_->Control(command_target, hal::MotorAction::kBackward,
                                           duty, duration_ms);
            } else if (action_text == "left") {
                accepted =
                    motor_->Control(hal::MotorTarget::kLeft, hal::MotorAction::kBackward,
                                    duty, duration_ms) &&
                    motor_->Control(hal::MotorTarget::kRight, hal::MotorAction::kForward,
                                    duty, duration_ms);
            } else if (action_text == "right") {
                accepted =
                    motor_->Control(hal::MotorTarget::kLeft, hal::MotorAction::kForward,
                                    duty, duration_ms) &&
                    motor_->Control(hal::MotorTarget::kRight, hal::MotorAction::kBackward,
                                    duty, duration_ms);
            } else {
                throw std::invalid_argument(
                    "action 只支持 forward/backward/left/right/stop/brake");
            }
            if (!accepted) throw std::runtime_error("底盘电机控制失败");

            const int applied_duty = stop_like ? 0 : duty;
            const int applied_duration = action_text == "stop" ? 0 : duration_ms;
            cJSON* result = cJSON_CreateObject();
            cJSON_AddBoolToObject(result, "accepted", accepted);
            cJSON_AddStringToObject(result, "action", action_text.c_str());
            cJSON_AddStringToObject(result, "target", target_text.c_str());
            cJSON_AddNumberToObject(result, "duty", applied_duty);
            cJSON_AddNumberToObject(result, "duration_ms", applied_duration);
            char* text = cJSON_PrintUnformatted(result);
            std::string out = text ? text : "{\"accepted\":true}";
            cJSON_free(text);
            cJSON_Delete(result);
            return McpTextResult(out);
        });

    mcp_.RegisterTool(
        "self.motor.stop",
        "立即停止双直流电机底盘。用户要求停下、取消动作或担心乱跑时调用。",
        {},
        [this](const cJSON*) -> std::string {
            if (!motor_ || !motor_->IsReady()) throw std::runtime_error("底盘电机未启用");
            if (!motor_->StopAll()) throw std::runtime_error("底盘电机停止失败");
            return McpTextResult("{\"accepted\":true,\"action\":\"stop\"}");
        });
}

void XiaozhiApp::PublishCameraState(const std::string& status) {
    if (!display_model_) return;
    std::vector<display::CameraModeSnapshot> modes;
    size_t selected = 0;
    {
        std::lock_guard<std::mutex> lock(camera_mutex_);
        selected = camera_mode_index_;
        modes.reserve(camera_modes_.size());
        for (const auto& mode : camera_modes_) {
            modes.push_back({mode.device, mode.format, mode.width, mode.height});
        }
    }
    display_model_->SetCameraModes(modes, selected, status);
}

void XiaozhiApp::RefreshCameraOptions(bool reopen) {
    std::vector<hal::CameraMode> discovered = hal::EnumerateCameraModes();
    size_t selected_index = 0;
    if (discovered.empty()) {
        {
            std::lock_guard<std::mutex> lock(camera_mutex_);
            camera_modes_.clear();
            camera_mode_index_ = 0;
        }
        runtime_settings_.camera_device.clear();
        runtime_settings_.camera_format.clear();
        runtime_settings_.camera_width = 0;
        runtime_settings_.camera_height = 0;
        PublishCameraState("未发现摄像头");
        PersistRuntimeSettings();
        return;
    }

    for (size_t i = 0; i < discovered.size(); ++i) {
        const auto& mode = discovered[i];
        if (mode.device == runtime_settings_.camera_device &&
            mode.format == runtime_settings_.camera_format &&
            mode.width == runtime_settings_.camera_width &&
            mode.height == runtime_settings_.camera_height) {
            selected_index = i;
            break;
        }
    }
    const hal::CameraMode selected = discovered[selected_index];
    if (reopen) camera_reopen_requested_.store(true, std::memory_order_release);
    runtime_settings_.camera_device = selected.device;
    runtime_settings_.camera_format = selected.format;
    runtime_settings_.camera_width = selected.width;
    runtime_settings_.camera_height = selected.height;
    {
        std::lock_guard<std::mutex> lock(camera_mutex_);
        camera_modes_ = std::move(discovered);
        camera_mode_index_ = selected_index;
    }
    PublishCameraState("已扫描到 " + std::to_string(discovered.size()) + " 个模式，当前 " +
                       selected.device + " " + selected.format + " " +
                       std::to_string(selected.width) + "x" + std::to_string(selected.height));
    PersistRuntimeSettings();
}

bool XiaozhiApp::ResolveServerConfig(AppConfig* cfg) {
    const std::string config_dir = XIAOZHI_CONFIG_DIR;

    // 只有用户显式指定 URL 时才跳过官方动态码绑定。
    if (cfg->url_explicit && !cfg->url.empty()) {
        ZI_LOGI(TAG, "使用手动服务器地址=%s", cfg->url.c_str());
        return true;
    }

    // OTA 绑定模式。
    if (display_model_) {
        display_model_->SetBound(false);
        display_model_->SetState(display::UiState::kBinding, "BINDING");
    }
    ota::OtaConfig oc;
    oc.ota_url = XIAOZHI_OTA_URL;
    oc.device_id = cfg->device_id;
    oc.client_id = cfg->client_id;
    oc.config_dir = config_dir;
    oc.system_info = BuildOtaSystemInfo(*cfg);

    // Luckfox/RV1106 没有 ESP32 eFuse 用户序列号，按官方无序列号分支发送
    // Activation-Version=1；不生成伪造序列号或伪造设备密钥。
    std::string secret;

    // 已持久化的服务器配置 -> 复用
    if (ota::LoadServerConfig(config_dir, &cfg->url, &cfg->token) && !cfg->url.empty() &&
        cfg->token != "test-token") {
        ZI_LOGI(TAG, "使用已保存的服务器配置，地址=%s", cfg->url.c_str());
        if (display_model_) display_model_->SetBound(true);
        return true;
    } else if (!cfg->token.empty() && cfg->token == "test-token") {
        // 官方未绑定响应中的占位 token 不能作为会话凭据复用。
        ZI_LOGW(TAG, "已忽略占位 WebSocket 令牌，重新进入绑定流程");
    }

    ZI_LOGI(TAG, "运行 OTA 绑定流程（%s）", oc.ota_url.c_str());
    while (!stop_capture_) {
        ota::CheckResult r;
        if (ota::OtaCheckVersion(oc, &r)) {
            if (r.has_activation_code) {
                // 命令行直接打印绑定码。
                printf("\n=====================================\n");
                printf("  请在 App 中输入绑定码绑定设备:\n");
                printf("         >>> %s <<<\n", r.activation_code.c_str());
                printf("=====================================\n\n");
                ZI_LOGI(TAG, "等待绑定……绑定码=%s", r.activation_code.c_str());
                if (display_model_) display_model_->SetActivationCode(r.activation_code);
                SpeakActivationCode(r.activation_code);
                // 未绑定响应也可能带占位 WebSocket/challenge；此时不能激活或保存
                // test-token，必须等待用户在 App 中完成绑定后再重新检查。
                int ms = r.activation_timeout_ms > 0 ? r.activation_timeout_ms : 30000;
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                continue;
            }
            if (r.has_challenge) {
                int st = 0;
                if (ota::OtaActivate(oc, r.challenge, secret, &st)) {
                    ZI_LOGI(TAG, "已提交激活请求（状态码=%d），重新检查", st);
                    std::this_thread::sleep_for(std::chrono::milliseconds(2000));
                    continue;
                }
                // 激活失败时不能回退使用同一响应中的 WebSocket 凭据。
                std::this_thread::sleep_for(std::chrono::milliseconds(5000));
                continue;
            }
            if (r.has_websocket) {
                // 某些官方兼容响应会包含字面值占位令牌 "test-token"。将其视为空
                // 令牌，避免把它作为 Authorization 发送或误认为有效会话。
                std::string ws_token = r.ws_token == "test-token" ? "" : r.ws_token;
                ota::SaveServerConfig(config_dir, r.ws_url, ws_token);
                cfg->url = r.ws_url;
                cfg->token = ws_token;
                ZI_LOGI(TAG, "绑定成功，WebSocket 地址=%s", cfg->url.c_str());
                if (display_model_) {
                    display_model_->SetActivationCode("");
                    display_model_->SetBound(true);
                }
                return true;
            }
            ZI_LOGW(TAG, "检查版本：状态码=%d 消息=%s 绑定码=%s", r.status, r.message.c_str(),
                    r.activation_code.c_str());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5000));
    }
    return false;
}

bool XiaozhiApp::ConfigureAudio(const AppConfig& cfg) {
    hal::AudioFormat fmt;
    fmt.sample_rate = AUDIO_SAMPLE_RATE;
    fmt.channels = AUDIO_CHANNELS;
    fmt.bits = AUDIO_BITS;
    if (!audio_ || !audio_->Open(fmt, cfg.audio_device)) {
        ZI_LOGE(TAG, "音频设备打开失败");
        return false;
    }
    const int volume = std::max(0, std::min(100, cfg.output_volume_percent));
    output_volume_percent_.store(volume, std::memory_order_relaxed);
    output_muted_.store(cfg.output_muted, std::memory_order_relaxed);
    if (display_model_) {
        display_model_->SetVolumePercent(volume);
        display_model_->SetVolumeMuted(cfg.output_muted);
    }
    ZI_LOGI(TAG, "软件播放音量=%d%% 静音=%s", volume, cfg.output_muted ? "开启" : "关闭");
    if (barge_in_config_.enabled && !audio_->SupportsDuplex()) {
        ZI_LOGW(TAG, "音频后端不支持双工，已禁用语音打断");
        barge_in_config_.enabled = false;
    } else if (barge_in_config_.enabled && !audio_->HasEchoCancellation()) {
        ZI_LOGW(TAG, "语音打断未启用 AEC：请使用耳机，否则可能误触发");
    }
    if (!codec_.Init(AUDIO_SAMPLE_RATE, AUDIO_SAMPLE_RATE, AUDIO_CHANNELS, AUDIO_FRAME_MS)) {
        ZI_LOGE(TAG, "Opus 编解码器初始化失败");
        return false;
    }
    if (!vad_.Init(AUDIO_SAMPLE_RATE, AUDIO_CHANNELS, barge_in_config_)) {
        ZI_LOGE(TAG, "语音打断 VAD 初始化失败");
        return false;
    }
    wake_word_config_ = cfg.wake_word;
    wake_word_config_.sample_rate = AUDIO_SAMPLE_RATE;
    wake_word_config_.channels = AUDIO_CHANNELS;
    wake_word_config_.warmup_ms = ClampWakeDetectorDelay(wake_word_config_.warmup_ms);
    wake_word_config_.rearm_cooldown_ms =
        ClampWakeDetectorDelay(wake_word_config_.rearm_cooldown_ms);
    wake_detector_armed_once_.store(false, std::memory_order_release);
    wake_detector_suppressed_until_ms_.store(0, std::memory_order_release);
    wake_detector_reset_pending_.store(false, std::memory_order_release);
    wake_word_detector_ = CreateWakeWordDetector(wake_word_config_);
    if (wake_word_config_.enabled && !wake_word_detector_) {
        ZI_LOGW(TAG, "语音唤醒引擎不可用（%s），回退到服务器聆听",
                wake_word_config_.engine.c_str());
    } else if (wake_word_detector_) {
        ZI_LOGI(TAG, "语音唤醒引擎=%s 唤醒词=%s", wake_word_detector_->name(),
                wake_word_config_.phrase.c_str());
    }
    return true;
}

void XiaozhiApp::ConfigureHeadServo() {
    nod_servo_.reset();
    head_servo_.reset();
    last_head_motion_emotion_.clear();
    last_head_motion_ms_ = 0;

    hal::ServoConfig config = hal::ServoConfigFromEnv();
    config.min_angle = runtime_settings_.servo_min_angle;
    config.max_angle = runtime_settings_.servo_max_angle;
    config.start_angle = runtime_settings_.servo_start_angle;
    hal::NodServoConfig nod_config = hal::NodServoConfigFromEnv();
    const std::string nod_gpio_dir = "/sys/class/gpio/gpio" + std::to_string(nod_config.gpio);
    const bool head_device_available = ::access(config.device.c_str(), F_OK) == 0;
    const bool nod_device_available = ::access(nod_gpio_dir.c_str(), F_OK) == 0 ||
                                      ::access("/sys/class/gpio/export", W_OK) == 0;
    servo_available_.store(head_device_available, std::memory_order_release);
    nod_servo_available_.store(false, std::memory_order_release);
    servo_enabled_.store(false, std::memory_order_release);

    if (runtime_settings_.servo_enabled && head_device_available) {
        std::unique_ptr<hal::HeadServo> servo(new hal::HeadServo(config));
        if (servo->Open()) {
            head_servo_ = std::move(servo);
            servo_enabled_.store(true, std::memory_order_release);
        } else {
            ZI_LOGW(TAG, "JC2804 摇头电机未就绪，保持串口关闭");
        }
    } else if (!head_device_available) {
        ZI_LOGW(TAG, "JC2804 摇头电机设备不存在：%s", config.device.c_str());
    }

    // 点头舵机独立于 JC2804 总开关，避免两个执行器一起启停。
    if (nod_config.enabled) {
        if (nod_device_available) {
            std::unique_ptr<hal::NodServo> nod(new hal::NodServo(nod_config));
            if (nod->Open()) {
                nod_servo_ = std::move(nod);
                nod_servo_available_.store(true, std::memory_order_release);
            } else {
                ZI_LOGW(TAG, "GPIO%d 点头舵机未就绪", nod_config.gpio);
            }
        } else {
            ZI_LOGW(TAG, "点头舵机 GPIO%d 不可用", nod_config.gpio);
        }
    }
    PublishServoState();
}

void XiaozhiApp::PublishServoState() {
    if (!display_model_) return;
    const bool available = servo_available_.load(std::memory_order_acquire) &&
                           (!head_servo_ || head_servo_->IsReady());
    hal::ServoConfig config = head_servo_ ? head_servo_->config() : hal::ServoConfigFromEnv();
    if (!head_servo_) {
        config.min_angle = runtime_settings_.servo_min_angle;
        config.max_angle = runtime_settings_.servo_max_angle;
        config.start_angle = runtime_settings_.servo_start_angle;
    }
    display_model_->SetServoState(available, available && servo_enabled_.load(), config.min_angle,
                                  config.max_angle, config.start_angle);
}

void XiaozhiApp::ConfigureMotor() {
    motor_.reset();
    const hal::MotorConfig config = hal::MotorConfigFromEnv();
    if (!config.enabled) {
        ZI_LOGI(TAG, "底盘电机已禁用");
        return;
    }
    std::unique_ptr<hal::MotorManager> motor(new hal::MotorManager(config));
    if (!motor->Open()) {
        ZI_LOGW(TAG, "底盘电机 HAL 未就绪，继续运行但不注册电机工具");
        return;
    }
    motor_ = std::move(motor);
}

bool XiaozhiApp::PersistRuntimeSettings() {
    runtime_settings_.volume_percent =
        output_volume_percent_.load(std::memory_order_relaxed);
    runtime_settings_.muted = output_muted_.load(std::memory_order_relaxed);
    return ota::SaveRuntimeSettings(XIAOZHI_CONFIG_DIR, runtime_settings_);
}

void XiaozhiApp::ConfigureVoiceLed() {
    voice_led_.reset();
    const hal::GpioLedConfig config = hal::GpioLedConfigFromEnv();
    if (!config.enabled) {
        ZI_LOGI(TAG, "外部 LED 已禁用");
        return;
    }
    std::unique_ptr<hal::GpioLed> led(new hal::GpioLed(config));
    if (!led->Open()) {
        ZI_LOGW(TAG, "外部 LED 未就绪，继续运行但不控制 GPIO%d", config.gpio);
        return;
    }
    voice_led_ = std::move(led);
}

void XiaozhiApp::SetVoiceLedPattern(hal::GpioLedPattern pattern) {
    if (voice_led_) voice_led_->SetPattern(pattern);
}

int XiaozhiApp::Start(const AppConfig& input) {
    ota::LoadRuntimeSettings(XIAOZHI_CONFIG_DIR, &runtime_settings_);
#if WIFI_CONTROLLER_ENABLED
    if (!wifi_controller_) {
        wifi_controller_.reset(new hal::WifiController(
            hal::WifiControllerConfig{}, [this](const hal::WifiControllerStatus& status) {
                HandleWifiStatus(status);
            }));
    }
    if (!wifi_controller_->Start()) {
        ZI_LOGW(TAG, "Wi-Fi 控制器线程启动失败，继续运行主服务");
    }
    HandleWifiStatus(wifi_controller_->Status());
#endif  // WIFI_CONTROLLER_ENABLED

    if (display_model_ && !ui_thread_) {
        stop_ui_ = false;
        ui_thread_.reset(new std::thread([this] { UiLoop(); }));
    }

    AppConfig cfg = input;
    if (!backend_injected_ && !ResolveServerConfig(&cfg)) {
        ZI_LOGE(TAG, "解析服务器配置失败");
        return -3;
    }
    device_id_ = cfg.device_id;
    client_id_ = cfg.client_id;
    barge_in_config_ = cfg.barge_in;
    if (display_model_) {
        display_model_->SetDeviceId(cfg.device_id);
        display_model_->SetClientId(cfg.client_id);
        display_model_->SetServiceUrl(cfg.url);
        display_model_->SetAudioDevice(cfg.audio_device);
        const hal::NetworkStatus network =
            wifi_controller_ ? wifi_controller_->Status().network : hal::GetNetworkStatus();
        display_model_->SetNetworkOnline(network.online);
        display_model_->SetNetworkDetails(network.interface_name, network.ip_address,
                                           network.ssid, network.signal_percent);
    }
    {
        // 上一次运行关闭后可能再次调用 Start()。使用 RequestShutdown() 相同的
        // 互斥锁重置谓词，避免并发等待线程观察到不完整的状态切换。
        std::lock_guard<std::mutex> lock(wake_mutex_);
        shutdown_requested_.store(false, std::memory_order_release);
    }
    if (!backend_) backend_ = CreateXiaozhiBackend();
    if (!backend_) {
        ZI_LOGE(TAG, "创建小智后端失败");
        return -5;
    }

    if (!ConfigureAudio(cfg)) return -2;
    ConfigureHeadServo();
    ConfigureMotor();
    ConfigureVoiceLed();
    RefreshCameraOptions(false);
    SetupMcp();
    if (!playback_thread_ || !playback_thread_->joinable()) {
        stop_playback_ = false;
        playback_thread_.reset(new std::thread([this] { PlaybackLoop(); }));
    }

    BackendConfig backend_cfg;
    backend_cfg.url = cfg.url;
    backend_cfg.token = cfg.token;
    backend_cfg.device_id = cfg.device_id;
    backend_cfg.client_id = cfg.client_id;
    backend_cfg.audio.sample_rate = AUDIO_SAMPLE_RATE;
    backend_cfg.audio.channels = AUDIO_CHANNELS;
    backend_cfg.audio.frame_duration = AUDIO_FRAME_MS;
    backend_cfg.echo_cancellation = audio_ && audio_->HasEchoCancellation();
    backend_cfg.mcp = true;

    int retry_ms = 1000;
    // 检测器模式等待本地语音或触摸唤醒后再连接。手动模式连接一次，并在 UI
    // 发送唤醒前保持传输闲置，符合现有的触摸交互方式。
    bool wait_for_wake = wake_word_detector_ != nullptr;
    bool wake_session_active = false;
    EnterIdle();
    while (!shutdown_requested_) {
        if (wait_for_wake) {
            bool consumed_wake = false;
            {
                std::unique_lock<std::mutex> lock(wake_mutex_);
                wake_cv_.wait(lock, [this] {
                    return shutdown_requested_ || wake_requested_.load(std::memory_order_acquire);
                });
                if (shutdown_requested_) break;
                // 持有 wake_mutex_ 时消费请求。与该交换操作竞争的生产者会阻塞，
                // 直到下一次等待谓词准备好。
                consumed_wake = wake_requested_.exchange(false, std::memory_order_acq_rel);
            }
            if (!consumed_wake) continue;
            {
                std::lock_guard<std::mutex> state_lock(state_mutex_);
                conversation_active_ = true;
            }
            if (display_model_) display_model_->BeginChatSession();
            wake_session_active = true;
            wake_channel_opened_ = false;
            wait_for_wake = false;
            if (wake_session_failed_) {
                // 失败运行已经完成清理。能唤醒此谓词的请求必然是新的本地唤醒，
                // 因此只消费标记并继续建立连接。
                wake_session_failed_ = false;
            }
        }
        // 新的本地检测器唤醒只拥有一次连接尝试。连接或握手失败后必须回到本地
        // IDLE，不能在没有新的语音唤醒时重试或上传。手动触摸模式保留原有的
        // 主动连接/重试行为。
        ZI_LOGI(TAG, "正在连接小智服务地址=%s……", cfg.url.c_str());
        // 传输连接建立在服务器 hello 之前。此期间不能让上一会话的标志导致
        // 触摸唤醒使用空的或过期的 session_id 发送 listen/start。
        wake_channel_opened_ = false;
        const uint64_t connection_generation =
            network_generation_.load(std::memory_order_acquire);
        if (!backend_->Connect(backend_cfg)) {
            ZI_LOGW(TAG, "连接失败，错误码=%d；将在 %dms 后重试", backend_->LastError(), retry_ms);
            if (wake_session_active) {
                if (wake_word_detector_) {
                    FailWakeSession("传输连接失败");
                    // FailWakeSession 已丢弃失败请求并进入检测器闲置状态。这里只消费
                    // 失败标记；过渡期间检测到的新唤醒必须保留到下一次等待。
                    wake_session_failed_ = false;
                } else {
                    {
                        std::lock_guard<std::mutex> state_lock(state_mutex_);
                        conversation_active_ = false;
                        if (display_model_) display_model_->EndChatSession();
                    }
                    EnterIdle();
                }
                wake_session_active = false;
                wait_for_wake = true;
                retry_ms = 1000;
                continue;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(retry_ms));
            retry_ms = retry_ms < 10000 ? retry_ms * 2 : 10000;
            continue;
        }
        if (network_generation_.load(std::memory_order_acquire) != connection_generation) {
            // Wi-Fi 在 TCP/TLS 建连期间发生切换时，旧 socket 即使返回成功也
            // 可能绑定旧路由。丢弃这次连接，让下一轮在新链路上重新建连。
            ZI_LOGW(TAG, "Wi-Fi 在服务器连接期间发生切换，丢弃旧服务器连接");
            backend_->Close();
            retry_ms = 1000;
            if (wake_session_active) {
                if (wake_word_detector_) {
                    FailWakeSession("Wi-Fi 切换");
                    wake_session_failed_ = false;
                    wait_for_wake = true;
                } else {
                    {
                        std::lock_guard<std::mutex> state_lock(state_mutex_);
                        conversation_active_ = false;
                        if (display_model_) display_model_->EndChatSession();
                    }
                    EnterIdle();
                    wait_for_wake = false;
                }
                wake_session_active = false;
            }
            continue;
        }
        ZI_LOGI(TAG, "传输已连接，等待后台 hello");
        auto session_started = std::chrono::steady_clock::now();
        int code = backend_->Run();
        long session_ms = (long)std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - session_started)
                              .count();
        const bool normal_session_close = code == 1000 || code == 1001 || code == 1005;
        if (normal_session_close || session_ms >= 30000) {
            retry_ms = 1000;
        } else {
            retry_ms = retry_ms < 10000 ? retry_ms * 2 : 10000;
        }
        ZI_LOGI(TAG, "后台循环已退出，代码=%d 持续时间=%ldms", code, session_ms);
        backend_->Close();
        const bool wake_failed = wake_session_failed_.load();
        const bool wake_handshake_failed = wake_session_active && !wake_channel_opened_.load();
        const bool was_active = conversation_active_.load();
        // 检测器唤醒在欢迎语音结束且本地播放排空前都不算已建立的对话。
        // 如果传输在此窗口内断开，则丢弃一次性唤醒会话，不要在没有新唤醒时
        // 重连并发送 listen/start。
        const bool wake_greeting_active = wake_greeting_pending_.load() ||
                                          wake_start_pending_.load();
        // 当前服务端在“你退下吧”等正常结束场景中不携带 WebSocket close code，
        // WsClient 按 RFC 语义返回 1005。该值应结束本轮会话，不能作为活动会话重连。
        const bool reconnect_active_session = was_active && !normal_session_close &&
                                               !wake_failed && !wake_handshake_failed &&
                                               !wake_greeting_active;
        bool wake_request_pending = false;
        {
            std::lock_guard<std::mutex> lock(wake_mutex_);
            wake_request_pending = wake_requested_.load(std::memory_order_acquire);
        }
        const bool fresh_wake_pending = wake_request_pending || wake_pending_.load();
        if (reconnect_active_session) {
            // 活动中的对话拥有重连权。与此路径竞争的 UI 请求已经过期，不能在
            // 稍后再次触发会话。
            ClearWakeRequest();
        } else if (wake_failed && fresh_wake_pending) {
            // FailWakeSession 已将设备返回检测器闲置状态。保留失败后到达的唤醒，
            // 用于下一次一次性连接，包括会将 conversation_active 标记为真的 UI 唤醒。
            wake_session_failed_ = false;
        } else if (was_active) {
            // 在清除 conversation_active_ 前先完成清理：CaptureLoop 将
            // IDLE + !conversation_active_ 视为可检测唤醒，因此这个顺序可以
            // 防止新唤醒与旧会话清理发生竞争。
            std::lock_guard<std::mutex> state_lock(state_mutex_);
            // Run() 展开退出期间，后台回调可能已经完成会话。使用检测器结果接受
            // 所用的同一把互斥锁重新检查；如果会话已经被清除，则保留清理后排队
            // 的新唤醒请求。
            if (conversation_active_.load(std::memory_order_acquire)) {
                ClearWakeSession();
                conversation_active_ = false;
                if (display_model_) display_model_->EndChatSession();
            }
        } else if (wake_failed) {
            // FailWakeSession 已进入检测器闲置状态。保留期间可能到达的新请求，
            // 这里只消费用于标记本轮失败的标志。
            wake_session_failed_ = false;
        }
        EnterIdle();
        // 只有检测器模式会用新的本地唤醒控制重连。禁用唤醒词时保留原有的主动
        // 重连行为；会话连接期间 UI 触摸仍可直接调用 EnterListening()
        // （即使 wake_requested_ 与重连竞争也不会造成影响）。
        wait_for_wake = wake_word_detector_ && !reconnect_active_session;
        // 只有由新本地唤醒发起的一次性连接需要执行唤醒会话失败处理。已经处于
        // 活动对话中的异常断开属于正常的重连尝试。
        wake_session_active = false;
        if (!wait_for_wake && !shutdown_requested_)
            std::this_thread::sleep_for(std::chrono::milliseconds(retry_ms));
    }
    stop_capture_ = true;
    if (audio_ && audio_->source()) audio_->source()->Interrupt();
    return 0;
}

int XiaozhiApp::Start(const std::string& url, const std::string& token,
                      const std::string& device_id, const std::string& client_id) {
    AppConfig cfg;
    cfg.url = url;
    cfg.token = token;
    cfg.device_id = device_id;
    cfg.client_id = client_id;
    // 兼容旧调用者：传入非空 URL 等价于显式自定义服务地址，不能误进入 OTA 绑定。
    cfg.url_explicit = !url.empty();
    return Start(cfg);
}

namespace {

bool EnvBool(const char* name, bool fallback) {
    const char* value = getenv(name);
    if (!value || !*value) return fallback;
    std::string normalized(value);
    for (char& c : normalized) c = (char)tolower((unsigned char)c);
    if (normalized == "1" || normalized == "true" || normalized == "on" || normalized == "yes")
        return true;
    if (normalized == "0" || normalized == "false" || normalized == "off" || normalized == "no")
        return false;
    return fallback;
}

int EnvInt(const char* name, int fallback) {
    const char* value = getenv(name);
    if (!value || !*value) return fallback;
    char* end = nullptr;
    errno = 0;
    long parsed = strtol(value, &end, 10);
    if (errno == ERANGE || !end || *end != '\0' || parsed < INT_MIN || parsed > INT_MAX)
        return fallback;
    return (int)parsed;
}

float EnvFloat(const char* name, float fallback) {
    const char* value = getenv(name);
    if (!value || !*value) return fallback;
    char* end = nullptr;
    errno = 0;
    const float parsed = strtof(value, &end);
    if (errno == ERANGE || !end || *end != '\0' || !std::isfinite(parsed)) return fallback;
    return parsed;
}

}  // namespace

AppConfig AppConfigFromEnv() {
    AppConfig c;
    const char* url = getenv("XIAOZHI_URL");
    const char* audio = getenv("XIAOZHI_AUDIO_DEVICE");
    const char* phrase = getenv("XIAOZHI_WAKEWORD_PHRASE");
    const char* wake_device = getenv("XIAOZHI_WAKEWORD_DEVICE");
    ota::RuntimeSettings persisted_settings;
    const bool has_persisted_settings =
        ota::LoadRuntimeSettings(XIAOZHI_CONFIG_DIR, &persisted_settings);

    c.url_explicit = url && *url;
    c.url = c.url_explicit ? url : XIAOZHI_DEFAULT_URL;
    c.client_id = hal::GetClientId();
    c.device_id = hal::GetDeviceId(c.client_id);
    c.audio_device = (audio && *audio) ? audio : AUDIO_DEVICE;
    const int persisted_volume = has_persisted_settings ? persisted_settings.volume_percent : -1;
    c.output_volume_percent = persisted_volume >= 0 ? persisted_volume : AUDIO_OUTPUT_VOLUME;
    c.output_muted = has_persisted_settings && persisted_settings.muted;

    c.barge_in.enabled = EnvBool("XIAOZHI_BARGE_IN", BARGE_IN_ENABLED != 0);
    c.barge_in.threshold = EnvInt("XIAOZHI_BARGE_THRESHOLD", BARGE_IN_THRESHOLD);
    c.barge_in.start_frames = EnvInt("XIAOZHI_BARGE_START_FRAMES", BARGE_IN_START_FRAMES);
    c.barge_in.release_frames = EnvInt("XIAOZHI_BARGE_RELEASE_FRAMES", BARGE_IN_RELEASE_FRAMES);
    c.barge_in.frame_ms = EnvInt("XIAOZHI_BARGE_FRAME_MS", BARGE_IN_FRAME_MS);

    c.wake_word.enabled = EnvBool("XIAOZHI_WAKEWORD", WAKE_WORD_ENABLED != 0);
    c.wake_word.engine = WAKE_WORD_ENGINE;
    c.wake_word.phrase = (phrase && *phrase) ? phrase : WAKE_WORD_PHRASE;
    c.wake_word.serial_device =
        (wake_device && *wake_device) ? wake_device : WAKE_WORD_SERIAL_DEVICE;
    c.wake_word.serial_baud =
        EnvInt("XIAOZHI_WAKEWORD_BAUD", WAKE_WORD_SERIAL_BAUD);
    c.wake_word.frame_ms = EnvInt("XIAOZHI_WAKEWORD_FRAME_MS", WAKE_WORD_FRAME_MS);
    c.wake_word.warmup_ms = EnvInt("XIAOZHI_WAKEWORD_WARMUP_MS", WAKE_WORD_WARMUP_MS);
    c.wake_word.rearm_cooldown_ms =
        EnvInt("XIAOZHI_WAKEWORD_REARM_COOLDOWN_MS", WAKE_WORD_REARM_COOLDOWN_MS);
    c.wake_word.vad_threshold =
        EnvInt("XIAOZHI_WAKEWORD_VAD_THRESHOLD", WAKE_WORD_VAD_THRESHOLD);
    c.wake_word.vad_start_ms =
        EnvInt("XIAOZHI_WAKEWORD_VAD_START_MS", WAKE_WORD_VAD_START_MS);
    c.wake_word.vad_release_ms =
        EnvInt("XIAOZHI_WAKEWORD_VAD_RELEASE_MS", WAKE_WORD_VAD_RELEASE_MS);
    c.wake_word.vad_threshold =
        EnvInt("XIAOZHI_WAKEWORD_VAD_THRESHOLD", WAKE_WORD_VAD_THRESHOLD);
    c.wake_word.vad_start_ms =
        EnvInt("XIAOZHI_WAKEWORD_VAD_START_MS", WAKE_WORD_VAD_START_MS);
    c.wake_word.vad_release_ms =
        EnvInt("XIAOZHI_WAKEWORD_VAD_RELEASE_MS", WAKE_WORD_VAD_RELEASE_MS);
    return c;
}

}  // namespace agent
}  // namespace zhi
