#include "port/xiaozhi_native_bridge.h"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

#include "agent/agent_app.h"
#include "agent/external_wake_word.h"
#include "agent/vad_wake_word.h"
#include "display/display_model.h"
#include "hal/hal_log.h"

#define TAG "native-xz"

namespace zhi {
namespace port {
namespace {

constexpr size_t kStatusSize = 64;
constexpr size_t kTranscriptSize = 512;
constexpr size_t kEmotionSize = 32;
constexpr size_t kActivationSize = 32;

void CopyText(char* destination, size_t capacity, const std::string& source) {
    if (!destination || capacity == 0) return;
    const size_t length = std::min(source.size(), capacity - 1);
    if (length > 0) std::memcpy(destination, source.data(), length);
    destination[length] = '\0';
}

class NativeRuntime {
public:
    ~NativeRuntime() { Stop(); }

    void Start() {
        Stop();

        std::lock_guard<std::mutex> lock(mutex_);
        if (running_.load(std::memory_order_acquire)) return;

        std::call_once(factory_once_, [] {
            std::signal(SIGPIPE, SIG_IGN);
            agent::RegisterExternalWakeWordDetectorFactory();
            agent::RegisterVadWakeWordDetectorFactory();
        });

        const agent::AppConfig config = agent::AppConfigFromEnv();
        if (std::getenv("XIAOZHI_DEBUG")) {
            hal::LogSetLevel(hal::LogLevel::kDebug);
        }

        display_model_.InitializeStorage(XIAOZHI_CONFIG_DIR);
        display_model_.SetDeviceId(config.device_id);
        display_model_.SetClientId(config.client_id);
        display_model_.SetServiceUrl(config.url);
        display_model_.SetAudioDevice(config.audio_device);
        display_model_.SetState(display::UiState::kIdle, "STARTING");
        display_model_.SetCommandHandler([this](display::UiCommand command) {
            if (app_) app_->PostUiCommand(command);
        });

        app_.reset(new agent::XiaozhiApp(nullptr, &display_model_));
        stopping_.store(false, std::memory_order_release);
        running_.store(true, std::memory_order_release);
        last_result_ = -1;
        worker_ = std::thread([this, config] {
            ZI_LOGI(TAG, "原生小智运行时启动：设备=%s 客户端=%s",
                    config.device_id.c_str(), config.client_id.c_str());
            const int result = app_ ? app_->Start(config) : -1;
            last_result_ = result;
            running_.store(false, std::memory_order_release);
            if (!stopping_.load(std::memory_order_acquire)) {
                display_model_.SetState(display::UiState::kError, "DISCONNECTED");
                ZI_LOGW(TAG, "原生小智运行时已退出：result=%d", result);
            }
        });
    }

    void RequestStop() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!app_) return;
        stopping_.store(true, std::memory_order_release);
        display_model_.Dispatch(display::UiCommand::kExitApp);
    }

    void Stop() {
        std::thread worker;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (worker_.joinable()) {
                stopping_.store(true, std::memory_order_release);
                if (app_) display_model_.Dispatch(display::UiCommand::kExitApp);
            }
            worker.swap(worker_);
        }
        if (worker.joinable()) worker.join();

        std::lock_guard<std::mutex> lock(mutex_);
        app_.reset();
        running_.store(false, std::memory_order_release);
        stopping_.store(false, std::memory_order_release);
    }

    int32_t IsRunning() const {
        return running_.load(std::memory_order_acquire) ? 1 : 0;
    }

    void ToggleTalk() {
        if (!running_.load(std::memory_order_acquire)) return;
        const display::DisplaySnapshot snapshot = display_model_.SnapshotForUi();
        const bool in_conversation =
            snapshot.state == display::UiState::kListening ||
            snapshot.state == display::UiState::kThinking ||
            snapshot.state == display::UiState::kSpeaking;
        display_model_.Dispatch(in_conversation ? display::UiCommand::kEndConversation
                                                : display::UiCommand::kWake);
    }

    void Snapshot(xiaozhi_native_snapshot_t* out) const {
        if (!out) return;
        std::memset(out, 0, sizeof(*out));
        const display::DisplaySnapshot snapshot = display_model_.SnapshotForUi();
        out->running = IsRunning();
        out->state = static_cast<int32_t>(snapshot.state);
        out->network_online = snapshot.network_online ? 1 : 0;
        out->bound = snapshot.bound ? 1 : 0;
        out->revision = snapshot.revision;
        CopyText(out->status, kStatusSize, snapshot.status);
        CopyText(out->transcript, kTranscriptSize, snapshot.transcript);
        CopyText(out->emotion, kEmotionSize, snapshot.emotion);
        CopyText(out->activation_code, kActivationSize, snapshot.activation_code);
    }

private:
    mutable std::mutex mutex_;
    display::DisplayModel display_model_;
    std::unique_ptr<agent::XiaozhiApp> app_;
    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopping_{false};
    std::once_flag factory_once_;
    int last_result_ = -1;
};

NativeRuntime& Runtime() {
    static NativeRuntime runtime;
    return runtime;
}

}  // namespace
}  // namespace port
}  // namespace zhi

extern "C" {

void xiaozhi_native_start(void) { zhi::port::Runtime().Start(); }
void xiaozhi_native_request_stop(void) { zhi::port::Runtime().RequestStop(); }
void xiaozhi_native_stop(void) { zhi::port::Runtime().Stop(); }
int32_t xiaozhi_native_is_running(void) { return zhi::port::Runtime().IsRunning(); }
void xiaozhi_native_toggle_talk(void) { zhi::port::Runtime().ToggleTalk(); }
void xiaozhi_native_snapshot(xiaozhi_native_snapshot_t* out) {
    zhi::port::Runtime().Snapshot(out);
}

}  // extern "C"
