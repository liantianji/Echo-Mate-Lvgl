#ifndef ZHI_EYE_AGENT_CONVERSATION_BACKEND_H
#define ZHI_EYE_AGENT_CONVERSATION_BACKEND_H

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace zhi {
namespace agent {

// 音频帧的协议中立表示。具体后端负责把它编码成自己的传输格式。
struct AudioStreamPacket {
    int sample_rate = 16000;
    int frame_duration = 60;
    uint32_t timestamp = 0;
    std::vector<uint8_t> payload;
};

struct BackendAudioParams {
    int sample_rate = 16000;
    int channels = 1;
    int frame_duration = 60;
};

struct BackendConfig {
    std::string url;
    std::string token;
    std::string device_id;
    std::string client_id;
    BackendAudioParams audio;
    bool echo_cancellation = false;
    bool mcp = true;
};

// 对话后端的稳定边界。应用层只依赖会话、音频和工具消息，不依赖 WebSocket。
// 后续替换为 MQTT、HTTP/2、厂商私有长连接或本地模型时，只需实现此接口。
class ConversationBackend {
public:
    using JsonCallback = std::function<void(const std::string& type, const std::string& json)>;
    using AudioCallback = std::function<void(AudioStreamPacket&& packet)>;
    using McpCallback = std::function<void(const std::string& jsonrpc_payload)>;
    using EventCallback = std::function<void()>;

    struct Callbacks {
        JsonCallback on_json;
        AudioCallback on_audio;
        McpCallback on_mcp;
        EventCallback on_channel_opened;
        EventCallback on_channel_closed;
        EventCallback on_network_error;
    };

    virtual ~ConversationBackend() = default;

    virtual void SetCallbacks(Callbacks callbacks) = 0;
    virtual bool Connect(const BackendConfig& config, int timeout_ms = 10000) = 0;
    virtual int Run() = 0;

    virtual bool SendAudio(const AudioStreamPacket& packet) = 0;
    virtual bool SendStartListening() = 0;
    virtual bool SendStopListening() = 0;
    virtual bool SendAbortSpeaking() = 0;
    virtual bool SendWakeWordDetected(const std::string& word) = 0;
    virtual bool SendMcpMessage(const std::string& jsonrpc_payload) = 0;

    virtual bool IsConnected() const = 0;
    virtual int LastError() const = 0;
    virtual const std::string& session_id() const = 0;
    virtual BackendAudioParams remote_audio() const = 0;
    virtual void Close() = 0;
};

// 创建内置 Xiaozhi 后端，也可显式注入。
std::unique_ptr<ConversationBackend> CreateXiaozhiBackend();

}  // namespace agent
}  // namespace zhi

#endif  // ZHI_EYE_AGENT_CONVERSATION_BACKEND_H
