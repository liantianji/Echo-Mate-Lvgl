#include "agent/xiaozhi_backend.h"

#include <cJSON.h>

#include "hal/hal_log.h"

#define TAG "backend"

namespace zhi {
namespace agent {

namespace {

std::string JsonString(const cJSON* root) {
    char* raw = root ? cJSON_PrintUnformatted(root) : nullptr;
    std::string out = raw ? raw : "{}";
    cJSON_free(raw);
    return out;
}

}  // namespace

void XiaozhiBackend::SetCallbacks(Callbacks callbacks) {
    callbacks_ = std::move(callbacks);

    protocol_.SetOnIncomingJson([this](const std::string& type, const cJSON* root) {
        if (callbacks_.on_json) callbacks_.on_json(type, JsonString(root));
    });
    protocol_.SetOnIncomingAudio([this](AudioStreamPacket&& packet) {
        if (callbacks_.on_audio) callbacks_.on_audio(std::move(packet));
    });
    protocol_.SetOnMcp([this](const std::string& payload) {
        if (callbacks_.on_mcp) callbacks_.on_mcp(payload);
    });
    protocol_.SetOnAudioChannelOpened([this]() {
        RefreshRemoteAudio();
        if (callbacks_.on_channel_opened) callbacks_.on_channel_opened();
    });
    protocol_.SetOnAudioChannelClosed([this]() {
        if (callbacks_.on_channel_closed) callbacks_.on_channel_closed();
    });
    protocol_.SetOnNetworkError([this]() {
        if (callbacks_.on_network_error) callbacks_.on_network_error();
    });
}

bool XiaozhiBackend::Connect(const BackendConfig& config, int timeout_ms) {
    remote_audio_ = config.audio;
    protocol_.SetAudioParams(config.audio.sample_rate, config.audio.channels,
                             config.audio.frame_duration);
    protocol_.SetFeatureFlags(config.echo_cancellation, config.mcp);
    return protocol_.Connect(config.url, config.token, config.device_id, config.client_id, timeout_ms);
}

int XiaozhiBackend::Run() { return protocol_.Run(); }

bool XiaozhiBackend::SendAudio(const AudioStreamPacket& packet) {
    return protocol_.SendAudio(packet);
}

bool XiaozhiBackend::SendStartListening() { return protocol_.SendStartListening(); }

bool XiaozhiBackend::SendStopListening() { return protocol_.SendStopListening(); }

bool XiaozhiBackend::SendAbortSpeaking() { return protocol_.SendAbortSpeaking(); }

bool XiaozhiBackend::SendWakeWordDetected(const std::string& word) {
    return protocol_.SendWakeWordDetected(word);
}

bool XiaozhiBackend::SendMcpMessage(const std::string& jsonrpc_payload) {
    return protocol_.SendMcpMessage(jsonrpc_payload);
}

bool XiaozhiBackend::IsConnected() const { return protocol_.IsConnected(); }

int XiaozhiBackend::LastError() const { return protocol_.GetLastError(); }

const std::string& XiaozhiBackend::session_id() const { return protocol_.session_id(); }

BackendAudioParams XiaozhiBackend::remote_audio() const { return remote_audio_; }

void XiaozhiBackend::RefreshRemoteAudio() {
    remote_audio_.sample_rate = protocol_.server_sample_rate();
    remote_audio_.frame_duration = protocol_.server_frame_duration();
}

void XiaozhiBackend::Close() { protocol_.Close(); }

std::unique_ptr<ConversationBackend> CreateXiaozhiBackend() {
    return std::unique_ptr<ConversationBackend>(new XiaozhiBackend());
}

}  // namespace agent
}  // namespace zhi
