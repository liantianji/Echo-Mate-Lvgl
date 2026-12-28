#ifndef ZHI_EYE_AGENT_XIAOZHI_BACKEND_H
#define ZHI_EYE_AGENT_XIAOZHI_BACKEND_H

#include "agent/conversation_backend.h"
#include "agent/xiaozhi_protocol.h"

namespace zhi {
namespace agent {

// Xiaozhi WebSocket 协议适配器。协议细节被限制在该类和 xiaozhi_protocol 内。
class XiaozhiBackend final : public ConversationBackend {
public:
    XiaozhiBackend() = default;
    ~XiaozhiBackend() override = default;

    void SetCallbacks(Callbacks callbacks) override;
    bool Connect(const BackendConfig& config, int timeout_ms = 10000) override;
    int Run() override;

    bool SendAudio(const AudioStreamPacket& packet) override;
    bool SendStartListening() override;
    bool SendStopListening() override;
    bool SendAbortSpeaking() override;
    bool SendWakeWordDetected(const std::string& word) override;
    bool SendMcpMessage(const std::string& jsonrpc_payload) override;

    bool IsConnected() const override;
    int LastError() const override;
    const std::string& session_id() const override;
    BackendAudioParams remote_audio() const override;
    void Close() override;

private:
    void RefreshRemoteAudio();

    XiaozhiProtocol protocol_;
    Callbacks callbacks_;
    BackendAudioParams remote_audio_;
};

}  // namespace agent
}  // namespace zhi

#endif  // ZHI_EYE_AGENT_XIAOZHI_BACKEND_H
