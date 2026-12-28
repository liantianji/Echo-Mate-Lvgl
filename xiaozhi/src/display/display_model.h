#ifndef ZHI_EYE_DISPLAY_DISPLAY_MODEL_H
#define ZHI_EYE_DISPLAY_DISPLAY_MODEL_H

#include <cstdint>
#include <chrono>
#include <functional>
#include <mutex>
#include <memory>
#include <string>
#include <vector>

namespace zhi {
namespace display {

// UI 状态与语音 Agent 解耦。显示线程只消费快照，Agent 线程只发布状态。
enum class UiState {
    kIdle = 0,
    kListening,
    kThinking,
    kSpeaking,
    kBinding,
    kOffline,
    kError,
    kSettings,
};

enum class UiPage {
    kHome = 0,
    kSettings,
    kWifi,
    kChat,
    kPhotos,
    kStorage,
};

enum class UiCommand {
    kWake,
    kEndConversation,
    kOpenSettings,
    kReturnHome,
    kLocalUnbind,
    kVolumeUp,
    kVolumeDown,
    kToggleMute,
    kSetVolume,
    kWifiScan,
    kWifiConnect,
    kWifiToggle,
    kToggleTheme,
    kCameraRescan,
    kCameraNextDevice,
    kCameraNextResolution,
    kServoToggle,
    kServoMinDown,
    kServoMinUp,
    kServoMaxDown,
    kServoMaxUp,
    kServoStartDown,
    kServoStartUp,
    kExitApp,   // Echo-Mate port: return to DeskBot launcher
};

enum class UiTheme {
    kDark = 0,
    kLight,
};

struct ChatRecord {
    std::string role;
    std::string text;
    std::string time;
    // 本地会话标识。旧版记录没有此字段时会归入 legacy 会话。
    std::string session_id;
};

struct ChatSession {
    std::string id;
    std::string title;
    std::string started_at;
    size_t message_count = 0;
};

struct StorageStats {
    size_t chat_records = 0;
    size_t chat_bytes = 0;
    size_t photo_count = 0;
    size_t photo_bytes = 0;
    size_t index_bytes = 0;
};

struct PhotoRecord {
    std::string label;
    std::string path;
    uint64_t timestamp_ms = 0;
    size_t bytes = 0;
    std::string result;
};

enum class PhotoStage { kIdle, kCapturing, kPreview, kUploading, kDone, kError, kCancelled };

struct WifiNetworkSnapshot {
    std::string ssid;
    int signal_percent = -1;
    bool secure = false;
};

struct CameraModeSnapshot {
    std::string device;
    std::string format;
    int width = 0;
    int height = 0;
};

struct DisplaySnapshot {
    UiState state = UiState::kIdle;
    UiPage page = UiPage::kHome;
    std::string emotion = "neutral";
    std::string status = "准备就绪";
    std::string transcript;
    std::vector<ChatRecord> chat_history;
    uint64_t chat_revision = 0;
    uint64_t storage_revision = 0;
    std::vector<PhotoRecord> photo_history;
    uint64_t photo_revision = 0;
    int photo_countdown = 0;
    UiTheme theme = UiTheme::kDark;
    PhotoStage photo_stage = PhotoStage::kIdle;
    std::string photo_path;
    std::string photo_status;
    std::shared_ptr<const std::string> photo_live_jpeg;
    uint64_t photo_frame_id = 0;
    uint64_t photo_frame_ack = 0;
    std::string activation_code;
    std::string error;
    std::string device_id;
    std::string client_id;
    std::string service_url;
    std::string audio_device;
    std::string network_interface;
    std::string network_ip;
    std::string network_ssid;
    int network_signal_percent = -1;
    std::vector<WifiNetworkSnapshot> wifi_networks;
    std::string wifi_status;
    std::string wifi_error;
    bool wifi_enabled = true;
    bool bound = false;
    bool network_online = false;
    int tcp_latency_ms = -1;
    bool tcp_latency_probe_complete = false;
    int volume_percent = -1;
    bool volume_muted = false;
    std::vector<CameraModeSnapshot> camera_modes;
    size_t camera_selected_index = 0;
    std::string camera_status;
    bool servo_available = false;
    bool servo_enabled = false;
    int servo_min_angle = -30;
    int servo_max_angle = 30;
    int servo_start_angle = 0;
    uint64_t revision = 0;
};

class DisplayModel {
public:
    using CommandHandler = std::function<void(UiCommand)>;

    DisplaySnapshot Snapshot() const;
    // The display loop uses this lightweight snapshot and reads history only
    // when its revision changes.
    DisplaySnapshot SnapshotForUi() const;
    std::vector<ChatRecord> ChatHistorySnapshot() const;
    std::vector<ChatRecord> ChatHistorySnapshot(const std::string& session_id) const;
    std::vector<ChatSession> ChatSessionsSnapshot() const;
    std::vector<PhotoRecord> PhotoHistorySnapshot() const;
    StorageStats StorageStatsSnapshot() const;

    void SetState(UiState state, const std::string& status = {});
    void SetPage(UiPage page);
    void SetEmotion(const std::string& emotion, int hold_ms = 0);
    void SetTranscript(const std::string& text);
    void AppendChat(const std::string& role, const std::string& text);
    // 开始一段独立的本地聊天。重复调用不会拆分同一段正在进行的对话。
    std::string BeginChatSession();
    void EndChatSession();
    bool ClearChatHistory();
    bool ClearPhotoHistory();
    bool ClearAllHistory();
    void SetTheme(UiTheme theme);
    void ToggleTheme();
    bool InitializeStorage(const std::string& directory);
    std::string StorePhoto(const std::string& image, const std::string& mime,
                           const std::string& question);
    void SetPhotoStage(PhotoStage stage, const std::string& status = {}, int seconds = 0);
    void SetPhotoFrame(std::string jpeg);
    void SetPhotoFrame(std::shared_ptr<const std::string> jpeg);
    void AcknowledgePhotoFrame(uint64_t frame_id);
    void CancelPhoto();
    bool PhotoCancelled() const;
    void FinishPhoto(const std::string& path, const std::string& result);
    void SetActivationCode(const std::string& code);
    void SetError(const std::string& error);
    void SetBound(bool bound);
    void SetNetworkOnline(bool online);
    void SetNetworkDetails(const std::string& interface_name, const std::string& ip,
                           const std::string& ssid = {}, int signal_percent = -1);
    bool SetTcpLatencyResult(const std::string& service_url, int latency_ms);
    void SetWifiStatus(const std::string& status, const std::string& error = {});
    void SetWifiEnabled(bool enabled);
    void SetWifiNetworks(const std::vector<WifiNetworkSnapshot>& networks);
    void SetWifiCredentials(const std::string& ssid, const std::string& password);
    bool TakeWifiCredentials(std::string* ssid, std::string* password);
    void SetVolumeRequest(int percent);
    bool TakeVolumeRequest(int* percent);
    void SetVolumePercent(int percent);
    void SetVolumeMuted(bool muted);
    void SetCameraModes(const std::vector<CameraModeSnapshot>& modes, size_t selected_index,
                        const std::string& status = {});
    void SetCameraStatus(const std::string& status);
    void SetServoState(bool available, bool enabled, int min_angle, int max_angle,
                       int start_angle);
    void SetDeviceId(const std::string& device_id);
    void SetClientId(const std::string& client_id);
    void SetServiceUrl(const std::string& service_url);
    void SetAudioDevice(const std::string& audio_device);

    void SetCommandHandler(CommandHandler handler);
    void Dispatch(UiCommand command) const;

private:
    void TouchLocked();
    bool SaveHistoryLocked();

    mutable std::mutex mutex_;
    DisplaySnapshot snapshot_;
    std::string storage_dir_;
    std::string current_chat_session_id_;
    bool chat_session_open_ = false;
    uint64_t chat_session_counter_ = 0;
    bool photo_cancelled_ = false;
    std::chrono::steady_clock::time_point emotion_hold_until_{};
    std::string deferred_emotion_;
    CommandHandler command_handler_;
    std::string wifi_request_ssid_;
    std::string wifi_request_password_;
    bool wifi_request_pending_ = false;
    int volume_request_percent_ = -1;
    bool volume_request_pending_ = false;
};

}  // namespace display
}  // namespace zhi

#endif  // ZHI_EYE_DISPLAY_DISPLAY_MODEL_H
