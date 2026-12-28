#ifndef ZHI_EYE_AGENT_XIAOZHI_PROTOCOL_H
#define ZHI_EYE_AGENT_XIAOZHI_PROTOCOL_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <cJSON.h>

#include "agent/conversation_backend.h"
#include "agent/ws_client.h"

namespace zhi {
namespace agent {

// 下行二进制协议版本：
//   2 = BinaryProtocol2（2 字节 version + 2 字节 type + 4 字节 reserved +
//       4 字节 ts + 4 字节 size）
//   3 = BinaryProtocol3（1 字节 type + 1 字节 reserved + 2 字节 size）
//   0 = 老式裸音频帧（无头部）
enum class BinaryVersion : int { kLegacy = 0, kV2 = 2, kV3 = 3 };

// 小智（xiaozhi）WebSocket 客户端协议层。
// 参考 open-xiaozhi/xiaozhi-esp32 的 WebsocketProtocol 设计，脱离 ESP-IDF 独立实现。
class XiaozhiProtocol {
public:
    // 应用侧回调。root 仅在回调内有效（协议负责维护 cJSON 生命周期）。
    using JsonCallback  = std::function<void(const std::string& type, const cJSON* root)>;
    using AudioCallback = std::function<void(AudioStreamPacket&& packet)>;
    using EventCallback = std::function<void()>;
    // MCP：收到 {"type":"mcp","payload":<JSON-RPC>} 后，回调传入 payload 原始 JSON。
    using McpCallback = std::function<void(const std::string& jsonrpcPayload)>;

    XiaozhiProtocol();
    ~XiaozhiProtocol();

    // 连接并完成 hello 握手。成功返回 true（并赋值 session_id）。
    bool Connect(const std::string& url, const std::string& token, const std::string& device_id,
                 const std::string& client_id, int timeout_ms = 10000);

    // 设置本端音频能力，后端适配器在连接前调用。
    void SetAudioParams(int sample_rate, int channels, int frame_duration);
    void SetFeatureFlags(bool aec, bool mcp);

    void SetBinaryVersion(BinaryVersion v) { version_ = v; }
    BinaryVersion binary_version() const { return version_; }

    void SetOnIncomingJson(JsonCallback cb) { on_json_ = std::move(cb); }
    void SetOnIncomingAudio(AudioCallback cb) { on_audio_ = std::move(cb); }
    void SetOnMcp(McpCallback cb) { on_mcp_ = std::move(cb); }
    void SetOnAudioChannelOpened(EventCallback cb) { on_channel_opened_ = std::move(cb); }
    void SetOnAudioChannelClosed(EventCallback cb) { on_channel_closed_ = std::move(cb); }
    void SetOnNetworkError(EventCallback cb) { on_net_error_ = std::move(cb); }

    const std::string& session_id() const { return session_id_; }
    int server_sample_rate() const { return server_sample_rate_; }
    int server_frame_duration() const { return server_frame_duration_; }
    bool IsConnected() const;
    int  GetLastError() const { return last_error_; }

    // 事件循环: 阻塞处理收到消息, 直到断开。返回断开码。
    int Run();

    // 上行指令
    bool SendAudio(const AudioStreamPacket& packet);
    bool SendStartListening();      // {"type":"listen","state":"start","mode":"auto"}
    bool SendStopListening();       // {"type":"listen","state":"stop"}
    bool SendAbortSpeaking();       // {"type":"abort"}
    bool SendWakeWordDetected(const std::string& word);
    bool SendMcpMessage(const std::string& jsonrpcPayload);  // 发送 MCP 工具调用结果

    void Close();

private:
    void BuildHello(std::string* out);
    bool ParseServerHello(const cJSON* root);
    bool HandleBinary(const uint8_t* data, size_t len);
    bool HandleText(const uint8_t* data, size_t len);
    bool SendText(const std::string& msg);

    WsClient ws_;
    BinaryVersion version_ = BinaryVersion::kV3;

    JsonCallback on_json_;
    AudioCallback on_audio_;
    McpCallback on_mcp_;
    EventCallback on_channel_opened_;
    EventCallback on_channel_closed_;
    EventCallback on_net_error_;

    std::string session_id_;
    int local_sample_rate_ = 16000;
    int local_channels_ = 1;
    int local_frame_duration_ = 60;
    bool feature_aec_ = false;
    bool feature_mcp_ = true;
    int server_sample_rate_ = 16000;
    int server_frame_duration_ = 60;
    int last_error_ = 0;
    std::atomic<bool> error_occurred_{false};
};

}  // namespace agent
}  // namespace zhi

#endif  // ZHI_EYE_AGENT_XIAOZHI_PROTOCOL_H
