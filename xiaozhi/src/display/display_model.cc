#include "display/display_model.h"

#include <algorithm>
#include <chrono>
#include <ctime>

#include "display/emotion_profile.h"

namespace zhi {
namespace display {

namespace {
std::string NewSessionId(uint64_t* counter) {
    const auto now = std::chrono::system_clock::now();
    const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(
                           now.time_since_epoch())
                           .count();
    const uint64_t sequence = counter ? ++(*counter) : 0;
    return "session-" + std::to_string(stamp) + "-" + std::to_string(sequence);
}

std::string SessionTitle(const std::string& text) {
    std::string title = text;
    for (char& c : title) {
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    }
    constexpr size_t kMaxTitleBytes = 72;
    if (title.size() <= kMaxTitleBytes) return title;
    size_t end = kMaxTitleBytes;
    while (end > 0 && (static_cast<unsigned char>(title[end]) & 0xc0) == 0x80) --end;
    title.resize(end);
    return title;
}
}  // namespace

void DisplayModel::TouchLocked() { ++snapshot_.revision; }

DisplaySnapshot DisplayModel::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    DisplaySnapshot result = snapshot_;
    if (!deferred_emotion_.empty() && std::chrono::steady_clock::now() >= emotion_hold_until_)
        result.emotion = deferred_emotion_;
    return result;
}

DisplaySnapshot DisplayModel::SnapshotForUi() const {
    std::lock_guard<std::mutex> lock(mutex_);
    DisplaySnapshot result;
    result.state = snapshot_.state;
    result.page = snapshot_.page;
    result.emotion = snapshot_.emotion;
    if (!deferred_emotion_.empty() && std::chrono::steady_clock::now() >= emotion_hold_until_)
        result.emotion = deferred_emotion_;
    result.status = snapshot_.status;
    result.transcript = snapshot_.transcript;
    result.chat_revision = snapshot_.chat_revision;
    result.storage_revision = snapshot_.storage_revision;
    result.photo_revision = snapshot_.photo_revision;
    result.photo_countdown = snapshot_.photo_countdown;
    result.theme = snapshot_.theme;
    result.photo_stage = snapshot_.photo_stage;
    result.photo_path = snapshot_.photo_path;
    result.photo_status = snapshot_.photo_status;
    result.photo_live_jpeg = snapshot_.photo_live_jpeg;
    result.photo_frame_id = snapshot_.photo_frame_id;
    result.photo_frame_ack = snapshot_.photo_frame_ack;
    result.activation_code = snapshot_.activation_code;
    result.error = snapshot_.error;
    result.device_id = snapshot_.device_id;
    result.client_id = snapshot_.client_id;
    result.service_url = snapshot_.service_url;
    result.audio_device = snapshot_.audio_device;
    result.network_interface = snapshot_.network_interface;
    result.network_ip = snapshot_.network_ip;
    result.network_ssid = snapshot_.network_ssid;
    result.network_signal_percent = snapshot_.network_signal_percent;
    result.wifi_networks = snapshot_.wifi_networks;
    result.wifi_status = snapshot_.wifi_status;
    result.wifi_error = snapshot_.wifi_error;
    result.wifi_enabled = snapshot_.wifi_enabled;
    result.bound = snapshot_.bound;
    result.network_online = snapshot_.network_online;
    result.tcp_latency_ms = snapshot_.tcp_latency_ms;
    result.tcp_latency_probe_complete = snapshot_.tcp_latency_probe_complete;
    result.volume_percent = snapshot_.volume_percent;
    result.volume_muted = snapshot_.volume_muted;
    result.camera_modes = snapshot_.camera_modes;
    result.camera_selected_index = snapshot_.camera_selected_index;
    result.camera_status = snapshot_.camera_status;
    result.servo_available = snapshot_.servo_available;
    result.servo_enabled = snapshot_.servo_enabled;
    result.servo_min_angle = snapshot_.servo_min_angle;
    result.servo_max_angle = snapshot_.servo_max_angle;
    result.servo_start_angle = snapshot_.servo_start_angle;
    result.revision = snapshot_.revision;
    return result;
}

std::vector<ChatRecord> DisplayModel::ChatHistorySnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_.chat_history;
}

std::vector<ChatRecord> DisplayModel::ChatHistorySnapshot(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (session_id.empty()) return snapshot_.chat_history;
    std::vector<ChatRecord> result;
    for (const auto& record : snapshot_.chat_history) {
        const std::string id = record.session_id.empty() ? "legacy" : record.session_id;
        if (id == session_id) result.push_back(record);
    }
    return result;
}

std::vector<ChatSession> DisplayModel::ChatSessionsSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ChatSession> result;
    for (const auto& record : snapshot_.chat_history) {
        const std::string id = record.session_id.empty() ? "legacy" : record.session_id;
        auto found = std::find_if(result.begin(), result.end(),
                                  [&](const ChatSession& session) { return session.id == id; });
        if (found == result.end()) {
            ChatSession session;
            session.id = id;
            session.started_at = record.time;
            session.title = record.role == "user" ? SessionTitle(record.text) : "新对话";
            session.message_count = 1;
            result.push_back(std::move(session));
        } else {
            ++found->message_count;
            if (found->title.empty() || found->title == "新对话") {
                if (record.role == "user") {
                    found->title = SessionTitle(record.text);
                }
            }
        }
    }
    return result;
}

std::vector<PhotoRecord> DisplayModel::PhotoHistorySnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_.photo_history;
}

void DisplayModel::SetState(UiState state, const std::string& status) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool changed = snapshot_.state != state;
    if (!status.empty() && snapshot_.status != status) changed = true;
    if (!changed) return;
    snapshot_.state = state;
    if (!status.empty()) snapshot_.status = status;
    TouchLocked();
}

void DisplayModel::SetPage(UiPage page) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.page == page) return;
    snapshot_.page = page;
    TouchLocked();
}

void DisplayModel::SetEmotion(const std::string& emotion, int hold_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = std::chrono::steady_clock::now();
    if (hold_ms == 0 && now < emotion_hold_until_) {
        deferred_emotion_ = CanonicalEmotion(emotion);
        return;
    }
    deferred_emotion_.clear();
    if (hold_ms > 0) emotion_hold_until_ = now + std::chrono::milliseconds(hold_ms);
    const std::string value = CanonicalEmotion(emotion);
    if (snapshot_.emotion == value) return;
    snapshot_.emotion = value;
    TouchLocked();
}

void DisplayModel::SetTranscript(const std::string& text) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.transcript == text) return;
    snapshot_.transcript = text;
    TouchLocked();
}

std::string DisplayModel::BeginChatSession() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (chat_session_open_ && !current_chat_session_id_.empty()) return current_chat_session_id_;
    current_chat_session_id_ = NewSessionId(&chat_session_counter_);
    chat_session_open_ = true;
    return current_chat_session_id_;
}

void DisplayModel::EndChatSession() {
    std::lock_guard<std::mutex> lock(mutex_);
    chat_session_open_ = false;
    current_chat_session_id_.clear();
}

void DisplayModel::AppendChat(const std::string& role, const std::string& text) {
    if (text.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!chat_session_open_ || current_chat_session_id_.empty()) {
        current_chat_session_id_ = NewSessionId(&chat_session_counter_);
        chat_session_open_ = true;
    }
    std::time_t now = std::time(nullptr) + 8 * 60 * 60;
    std::tm time{};
    gmtime_r(&now, &time);
    char label[32];
    std::strftime(label, sizeof(label), "%m-%d %H:%M", &time);
    std::string bounded = text.substr(0, 4096);
    if (text.size() > 4096) {
        size_t end = 4096;
        while (end && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80) --end;
        bounded = text.substr(0, end);
    }
    snapshot_.chat_history.push_back({role, bounded, label, current_chat_session_id_});
    constexpr size_t kMaxChatRecords = 100;
    if (snapshot_.chat_history.size() > kMaxChatRecords)
        snapshot_.chat_history.erase(snapshot_.chat_history.begin());
    ++snapshot_.chat_revision;
    TouchLocked();
    SaveHistoryLocked();
}

void DisplayModel::SetTheme(UiTheme theme) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.theme == theme) return;
    snapshot_.theme = theme;
    TouchLocked();
    SaveHistoryLocked();
}

void DisplayModel::ToggleTheme() {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.theme = snapshot_.theme == UiTheme::kDark ? UiTheme::kLight : UiTheme::kDark;
    TouchLocked();
    SaveHistoryLocked();
}

void DisplayModel::SetPhotoStage(PhotoStage stage, const std::string& status, int seconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool changed = snapshot_.photo_stage != stage ||
                         snapshot_.photo_status != status ||
                         snapshot_.photo_countdown != seconds;
    if (stage == PhotoStage::kCapturing) {
        photo_cancelled_ = false;
        snapshot_.photo_path.clear();
    }
    if (stage == PhotoStage::kCapturing || stage == PhotoStage::kIdle) {
        snapshot_.photo_live_jpeg.reset();
        snapshot_.photo_frame_ack = 0;
    }
    snapshot_.photo_stage = stage;
    snapshot_.photo_status = status;
    snapshot_.photo_countdown = seconds;
    if (!changed) return;
    ++snapshot_.photo_revision;
    TouchLocked();
}

void DisplayModel::SetPhotoFrame(std::string jpeg) {
    SetPhotoFrame(std::make_shared<const std::string>(std::move(jpeg)));
}

void DisplayModel::SetPhotoFrame(std::shared_ptr<const std::string> jpeg) {
    if (!jpeg) return;
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.photo_live_jpeg = std::move(jpeg);
    ++snapshot_.photo_frame_id;
    ++snapshot_.photo_revision;
    TouchLocked();
}

void DisplayModel::AcknowledgePhotoFrame(uint64_t frame_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.photo_frame_ack = std::max(snapshot_.photo_frame_ack, frame_id);
}

void DisplayModel::CancelPhoto() {
    std::lock_guard<std::mutex> lock(mutex_);
    photo_cancelled_ = true;
}

bool DisplayModel::PhotoCancelled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return photo_cancelled_;
}

void DisplayModel::FinishPhoto(const std::string& path, const std::string& result) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool changed = false;
    for (auto& photo : snapshot_.photo_history) {
        if (photo.path == path && photo.result != result) {
            photo.result = result;
            changed = true;
        }
    }
    if (!changed) return;
    ++snapshot_.photo_revision;
    TouchLocked();
    SaveHistoryLocked();
}

void DisplayModel::SetActivationCode(const std::string& code) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.activation_code == code) return;
    snapshot_.activation_code = code;
    TouchLocked();
}

void DisplayModel::SetError(const std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string status = error.empty() ? snapshot_.status : error;
    if (snapshot_.error == error && snapshot_.status == status) return;
    snapshot_.error = error;
    if (!error.empty()) snapshot_.status = error;
    TouchLocked();
}

void DisplayModel::SetBound(bool bound) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.bound == bound) return;
    snapshot_.bound = bound;
    TouchLocked();
}

void DisplayModel::SetNetworkOnline(bool online) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool changed = snapshot_.network_online != online ||
                         (!online && (snapshot_.tcp_latency_ms != -1 ||
                                      snapshot_.tcp_latency_probe_complete));
    if (!changed) return;
    snapshot_.network_online = online;
    if (!online) {
        snapshot_.tcp_latency_ms = -1;
        snapshot_.tcp_latency_probe_complete = false;
    }
    TouchLocked();
}

void DisplayModel::SetNetworkDetails(const std::string& interface_name,
                                     const std::string& ip, const std::string& ssid,
                                     int signal_percent) {
    std::lock_guard<std::mutex> lock(mutex_);
    const int normalized_signal = std::max(-1, std::min(100, signal_percent));
    if (snapshot_.network_interface == interface_name && snapshot_.network_ip == ip &&
        snapshot_.network_ssid == ssid &&
        snapshot_.network_signal_percent == normalized_signal)
        return;
    snapshot_.network_interface = interface_name;
    snapshot_.network_ip = ip;
    snapshot_.network_ssid = ssid;
    snapshot_.network_signal_percent = normalized_signal;
    TouchLocked();
}

bool DisplayModel::SetTcpLatencyResult(const std::string& service_url, int latency_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!snapshot_.network_online || service_url.empty() ||
        snapshot_.service_url != service_url)
        return false;
    const int normalized_latency = std::max(-1, latency_ms);
    if (snapshot_.tcp_latency_ms == normalized_latency &&
        snapshot_.tcp_latency_probe_complete)
        return true;
    snapshot_.tcp_latency_ms = normalized_latency;
    snapshot_.tcp_latency_probe_complete = true;
    TouchLocked();
    return true;
}

void DisplayModel::SetWifiStatus(const std::string& status, const std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.wifi_status == status && snapshot_.wifi_error == error) return;
    snapshot_.wifi_status = status;
    snapshot_.wifi_error = error;
    TouchLocked();
}

void DisplayModel::SetWifiEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.wifi_enabled == enabled) return;
    snapshot_.wifi_enabled = enabled;
    TouchLocked();
}

void DisplayModel::SetWifiNetworks(const std::vector<WifiNetworkSnapshot>& networks) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.wifi_networks.size() == networks.size()) {
        bool equal = true;
        for (size_t i = 0; i < networks.size(); ++i) {
            if (snapshot_.wifi_networks[i].ssid != networks[i].ssid ||
                snapshot_.wifi_networks[i].signal_percent != networks[i].signal_percent ||
                snapshot_.wifi_networks[i].secure != networks[i].secure) {
                equal = false;
                break;
            }
        }
        if (equal) return;
    }
    snapshot_.wifi_networks = networks;
    TouchLocked();
}

void DisplayModel::SetWifiCredentials(const std::string& ssid, const std::string& password) {
    std::lock_guard<std::mutex> lock(mutex_);
    wifi_request_ssid_ = ssid;
    wifi_request_password_ = password;
    wifi_request_pending_ = true;
}

bool DisplayModel::TakeWifiCredentials(std::string* ssid, std::string* password) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!wifi_request_pending_) return false;
    if (ssid) *ssid = wifi_request_ssid_;
    if (password) *password = wifi_request_password_;
    wifi_request_ssid_.clear();
    wifi_request_password_.clear();
    wifi_request_pending_ = false;
    return true;
}

void DisplayModel::SetVolumeRequest(int percent) {
    std::lock_guard<std::mutex> lock(mutex_);
    volume_request_percent_ = std::max(0, std::min(100, percent));
    volume_request_pending_ = true;
}

bool DisplayModel::TakeVolumeRequest(int* percent) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!volume_request_pending_) return false;
    if (percent) *percent = volume_request_percent_;
    volume_request_percent_ = -1;
    volume_request_pending_ = false;
    return true;
}

void DisplayModel::SetVolumePercent(int percent) {
    std::lock_guard<std::mutex> lock(mutex_);
    const int normalized = std::max(-1, std::min(100, percent));
    if (snapshot_.volume_percent == normalized) return;
    snapshot_.volume_percent = normalized;
    TouchLocked();
}

void DisplayModel::SetVolumeMuted(bool muted) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.volume_muted == muted) return;
    snapshot_.volume_muted = muted;
    TouchLocked();
}

void DisplayModel::SetCameraModes(const std::vector<CameraModeSnapshot>& modes,
                                  size_t selected_index, const std::string& status) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (modes.empty()) selected_index = 0;
    else selected_index = std::min(selected_index, modes.size() - 1);
    snapshot_.camera_modes = modes;
    snapshot_.camera_selected_index = selected_index;
    snapshot_.camera_status = status;
    TouchLocked();
}

void DisplayModel::SetCameraStatus(const std::string& status) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.camera_status == status) return;
    snapshot_.camera_status = status;
    TouchLocked();
}

void DisplayModel::SetServoState(bool available, bool enabled, int min_angle, int max_angle,
                                 int start_angle) {
    std::lock_guard<std::mutex> lock(mutex_);
    min_angle = std::max(-360, std::min(360, min_angle));
    max_angle = std::max(-360, std::min(360, max_angle));
    if (min_angle > max_angle) std::swap(min_angle, max_angle);
    start_angle = std::max(min_angle, std::min(max_angle, start_angle));
    if (snapshot_.servo_available == available && snapshot_.servo_enabled == enabled &&
        snapshot_.servo_min_angle == min_angle && snapshot_.servo_max_angle == max_angle &&
        snapshot_.servo_start_angle == start_angle) {
        return;
    }
    snapshot_.servo_available = available;
    snapshot_.servo_enabled = enabled;
    snapshot_.servo_min_angle = min_angle;
    snapshot_.servo_max_angle = max_angle;
    snapshot_.servo_start_angle = start_angle;
    TouchLocked();
}

void DisplayModel::SetDeviceId(const std::string& device_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.device_id == device_id) return;
    snapshot_.device_id = device_id;
    TouchLocked();
}

void DisplayModel::SetClientId(const std::string& client_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.client_id == client_id) return;
    snapshot_.client_id = client_id;
    TouchLocked();
}

void DisplayModel::SetServiceUrl(const std::string& service_url) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.service_url == service_url) return;
    if (snapshot_.service_url != service_url) {
        snapshot_.tcp_latency_ms = -1;
        snapshot_.tcp_latency_probe_complete = false;
    }
    snapshot_.service_url = service_url;
    TouchLocked();
}

void DisplayModel::SetAudioDevice(const std::string& audio_device) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.audio_device == audio_device) return;
    snapshot_.audio_device = audio_device;
    TouchLocked();
}

void DisplayModel::SetCommandHandler(CommandHandler handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    command_handler_ = std::move(handler);
}

void DisplayModel::Dispatch(UiCommand command) const {
    CommandHandler handler;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        handler = command_handler_;
    }
    if (handler) handler(command);
}

}  // namespace display
}  // namespace zhi
