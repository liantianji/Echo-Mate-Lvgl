#include "agent/xiaozhi_protocol.h"

#include <arpa/inet.h>
#include <cctype>
#include <cstring>

#include "config/app_config.h"
#include "hal/hal_log.h"

#define TAG "xz"

namespace zhi {
namespace agent {

namespace {

constexpr int kServerHelloTimeoutMs = 10000;

std::string MacHeaderValue(const std::string& device_id) {
    if (device_id.size() != 12) return device_id;
    for (char c : device_id) {
        if (!std::isxdigit((unsigned char)c)) return device_id;
    }
    std::string mac;
    mac.reserve(17);
    for (size_t i = 0; i < device_id.size(); i += 2) {
        if (!mac.empty()) mac += ':';
        mac += device_id.substr(i, 2);
    }
    for (char& c : mac) c = (char)std::tolower((unsigned char)c);
    return mac;
}

#pragma pack(push, 1)
struct BinaryProtocol2 {
    uint16_t version;
    uint16_t type;
    uint32_t reserved;
    uint32_t timestamp;
    uint32_t payload_size;
    uint8_t payload[];
};
struct BinaryProtocol3 {
    uint8_t type;
    uint8_t reserved;
    uint16_t payload_size;
    uint8_t payload[];
};
#pragma pack(pop)

bool ValidSampleRate(int value) {
    return value == 8000 || value == 12000 || value == 16000 || value == 24000 || value == 48000;
}

bool ValidFrameDuration(int value) {
    return value == 5 || value == 10 || value == 20 || value == 40 || value == 60;
}

}  // namespace

XiaozhiProtocol::XiaozhiProtocol()
    : version_(static_cast<BinaryVersion>(XIAOZHI_BINARY_VERSION)),
      local_sample_rate_(AUDIO_SAMPLE_RATE),
      local_channels_(AUDIO_CHANNELS),
      local_frame_duration_(AUDIO_FRAME_MS),
      server_sample_rate_(AUDIO_SAMPLE_RATE),
      server_frame_duration_(AUDIO_FRAME_MS) {}
XiaozhiProtocol::~XiaozhiProtocol() { Close(); }

void XiaozhiProtocol::SetAudioParams(int sample_rate, int channels, int frame_duration) {
    local_sample_rate_ = sample_rate;
    local_channels_ = channels;
    local_frame_duration_ = frame_duration;
    server_sample_rate_ = sample_rate;
    server_frame_duration_ = frame_duration;
}

void XiaozhiProtocol::SetFeatureFlags(bool aec, bool mcp) {
    feature_aec_ = aec;
    feature_mcp_ = mcp;
}

bool XiaozhiProtocol::SendText(const std::string& msg) {
    if (!ws_.Send(msg)) {
        ZI_LOGE(TAG, "发送文本失败：%s", msg.c_str());
        error_occurred_ = true;
        return false;
    }
    return true;
}

void XiaozhiProtocol::BuildHello(std::string* out) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddNumberToObject(root, "version", (int)version_);
    cJSON* features = cJSON_CreateObject();
    cJSON_AddBoolToObject(features, "aec", feature_aec_);
    cJSON_AddBoolToObject(features, "mcp", feature_mcp_);
    cJSON_AddItemToObject(root, "features", features);
    cJSON_AddStringToObject(root, "transport", "websocket");
    cJSON* audio = cJSON_CreateObject();
    cJSON_AddStringToObject(audio, "format", "opus");
    cJSON_AddNumberToObject(audio, "sample_rate", local_sample_rate_);
    cJSON_AddNumberToObject(audio, "channels", local_channels_);
    cJSON_AddNumberToObject(audio, "frame_duration", local_frame_duration_);
    cJSON_AddItemToObject(root, "audio_params", audio);

    char* s = cJSON_PrintUnformatted(root);
    *out = s ? s : "{}";
    cJSON_free(s);
    cJSON_Delete(root);
}

bool XiaozhiProtocol::Connect(const std::string& url, const std::string& token,
                              const std::string& device_id, const std::string& client_id,
                              int timeout_ms) {
    error_occurred_ = false;
    session_id_.clear();

    ws_.ClearHeaders();
    std::string auth;
    if (!token.empty()) {
        auth = token.find(' ') == std::string::npos ? "Bearer " + token : token;
        ws_.SetHeader("Authorization", auth);
    }
    ws_.SetHeader("Protocol-Version", std::to_string((int)version_));
    // 官方服务要求 WebSocket 的 Device-Id 使用标准 MAC 表示，
    // 与 OTA 请求头保持一致（AA:BB:CC:DD:EE:FF）。
    ws_.SetHeader("Device-Id", MacHeaderValue(device_id));
    ws_.SetHeader("Client-Id", client_id);

    ws_.SetMessageCallback([this](const uint8_t* data, size_t len, bool binary) {
        if (binary) HandleBinary(data, len);
        else HandleText(data, len);
    });
    ws_.SetCloseCallback([this](int code, const std::string& reason) {
        ZI_LOGW(TAG, "通道已关闭：代码=%d 原因=%s", code, reason.c_str());
        if (on_channel_closed_) on_channel_closed_();
    });

    if (!ws_.Connect(url, timeout_ms)) {
        ZI_LOGE(TAG, "连接失败：%s", url.c_str());
        last_error_ = ws_.GetLastError();
        if (on_net_error_) on_net_error_();
        return false;
    }

    // 发送 hello。
    std::string hello;
    BuildHello(&hello);
    ZI_LOGI(TAG, "hello：%s", hello.c_str());
    if (!SendText(hello)) {
        last_error_ = 4;
        return false;
    }
    // 传输层握手已经完成，但在服务器 hello 提供 session_id 和协商后的音频参数
    // 前，会话还不可用。这里只限制第一次接收的等待时间；ParseServerHello()
    // 会恢复闲置超时设置，使正常会话可以无限等待用户语音/TTS。
    ws_.SetReadTimeout(kServerHelloTimeoutMs);
    return true;
}

bool XiaozhiProtocol::IsConnected() const { return ws_.IsConnected() && !error_occurred_; }

bool XiaozhiProtocol::ParseServerHello(const cJSON* root) {
    const cJSON* session = cJSON_GetObjectItem(root, "session_id");
    if (!cJSON_IsString(session) || !session->valuestring || session->valuestring[0] == '\0') {
        // 传输层 WebSocket 握手成功并不代表小智会话可用。在这里拒绝空 ID，
        // 可以避免应用在缺少凭据时发送 listen/start 帧。
        ZI_LOGE(TAG, "服务器 hello 缺少 session_id");
        error_occurred_ = true;
        last_error_ = 5;
        ws_.Close();
        return false;
    }
    session_id_ = session->valuestring;
    ZI_LOGI(TAG, "session_id=%s", session_id_.c_str());
    ws_.SetReadTimeout(0);
    const cJSON* audio = cJSON_GetObjectItem(root, "audio_params");
    if (cJSON_IsObject(audio)) {
        const cJSON* sr = cJSON_GetObjectItem(audio, "sample_rate");
        const cJSON* fd = cJSON_GetObjectItem(audio, "frame_duration");
        if (cJSON_IsNumber(sr) && ValidSampleRate(sr->valueint)) {
            server_sample_rate_ = sr->valueint;
        } else if (cJSON_IsNumber(sr)) {
            ZI_LOGW(TAG, "忽略不支持的服务器采样率=%d", sr->valueint);
        }
        if (cJSON_IsNumber(fd) && ValidFrameDuration(fd->valueint)) {
            server_frame_duration_ = fd->valueint;
        } else if (cJSON_IsNumber(fd)) {
            ZI_LOGW(TAG, "忽略不支持的服务器帧时长=%d", fd->valueint);
        }
    }
    ZI_LOGI(TAG, "服务器 hello：%dHz 帧时长=%dms", server_sample_rate_, server_frame_duration_);
    if (on_channel_opened_) on_channel_opened_();
    return true;
}

bool XiaozhiProtocol::HandleText(const uint8_t* data, size_t len) {
    cJSON* root = cJSON_ParseWithLength((const char*)data, (size_t)len);
    if (!root) return false;
    const cJSON* type = cJSON_GetObjectItem(root, "type");
    std::string t = cJSON_IsString(type) ? type->valuestring : "";
    if (t == "hello") {
        const bool ok = ParseServerHello(root);
        cJSON_Delete(root);
        return ok;
    }
    if (t == "mcp") {
        // 将 payload（JSON-RPC）转发给 MCP 服务端。
        const cJSON* payload = cJSON_GetObjectItem(root, "payload");
        if (cJSON_IsObject(payload) && on_mcp_) {
            char* s = cJSON_PrintUnformatted(payload);
            if (s) { on_mcp_(s); cJSON_free(s); }
        }
        cJSON_Delete(root);
        return true;
    }
    if (on_json_) on_json_(t, root);
    cJSON_Delete(root);
    return true;
}

bool XiaozhiProtocol::HandleBinary(const uint8_t* data, size_t len) {
    AudioStreamPacket pkt;
    pkt.sample_rate = server_sample_rate_;
    pkt.frame_duration = server_frame_duration_;

    if (version_ == BinaryVersion::kV2) {
        if (len < sizeof(BinaryProtocol2)) return false;
        const BinaryProtocol2* bp = (const BinaryProtocol2*)data;
        if (ntohs(bp->version) != 2 || ntohs(bp->type) != 0) return false;
        uint32_t size = ntohl(bp->payload_size);
        if (size != len - sizeof(BinaryProtocol2)) return false;
        pkt.timestamp = ntohl(bp->timestamp);
        pkt.payload.assign(bp->payload, bp->payload + size);
    } else if (version_ == BinaryVersion::kV3) {
        if (len < sizeof(BinaryProtocol3)) return false;
        const BinaryProtocol3* bp = (const BinaryProtocol3*)data;
        if (bp->type != 0) return false;
        uint32_t size = (uint32_t)ntohs(bp->payload_size);
        if (size != len - sizeof(BinaryProtocol3)) return false;
        pkt.payload.assign(bp->payload, bp->payload + size);
    } else {
        pkt.payload.assign(data, data + len);  // legacy 裸帧
    }
    if (on_audio_) on_audio_(std::move(pkt));
    return true;
}

bool XiaozhiProtocol::SendAudio(const AudioStreamPacket& packet) {
    if (version_ == BinaryVersion::kV2) {
        if (packet.payload.size() > UINT32_MAX) return false;
        std::vector<uint8_t> frame(sizeof(BinaryProtocol2) + packet.payload.size());
        BinaryProtocol2* bp = (BinaryProtocol2*)frame.data();
        bp->version = htons(2);
        bp->type = 0;
        bp->reserved = 0;
        bp->timestamp = htonl(packet.timestamp);
        bp->payload_size = htonl((uint32_t)packet.payload.size());
        memcpy(bp->payload, packet.payload.data(), packet.payload.size());
        return ws_.SendBinary(frame.data(), frame.size());
    } else if (version_ == BinaryVersion::kV3) {
        if (packet.payload.size() > 0xFFFF) return false;
        std::vector<uint8_t> frame(sizeof(BinaryProtocol3) + packet.payload.size());
        BinaryProtocol3* bp = (BinaryProtocol3*)frame.data();
        bp->type = 0;
        bp->reserved = 0;
        bp->payload_size = htons((uint16_t)packet.payload.size());
        memcpy(bp->payload, packet.payload.data(), packet.payload.size());
        return ws_.SendBinary(frame.data(), frame.size());
    }
    return ws_.SendBinary(packet.payload.data(), packet.payload.size());
}

bool XiaozhiProtocol::SendStartListening() {
    cJSON* root = cJSON_CreateObject();
    if (!root) return false;
    cJSON_AddStringToObject(root, "session_id", session_id_.c_str());
    cJSON_AddStringToObject(root, "type", "listen");
    cJSON_AddStringToObject(root, "state", "start");
    cJSON_AddStringToObject(root, "mode", "auto");
    char* raw = cJSON_PrintUnformatted(root);
    bool ok = raw && SendText(raw);
    cJSON_free(raw);
    cJSON_Delete(root);
    return ok;
}

bool XiaozhiProtocol::SendStopListening() {
    cJSON* root = cJSON_CreateObject();
    if (!root) return false;
    cJSON_AddStringToObject(root, "session_id", session_id_.c_str());
    cJSON_AddStringToObject(root, "type", "listen");
    cJSON_AddStringToObject(root, "state", "stop");
    char* raw = cJSON_PrintUnformatted(root);
    bool ok = raw && SendText(raw);
    cJSON_free(raw);
    cJSON_Delete(root);
    return ok;
}

bool XiaozhiProtocol::SendAbortSpeaking() {
    cJSON* root = cJSON_CreateObject();
    if (!root) return false;
    cJSON_AddStringToObject(root, "session_id", session_id_.c_str());
    cJSON_AddStringToObject(root, "type", "abort");
    char* raw = cJSON_PrintUnformatted(root);
    bool ok = raw && SendText(raw);
    cJSON_free(raw);
    cJSON_Delete(root);
    return ok;
}

bool XiaozhiProtocol::SendWakeWordDetected(const std::string& word) {
    cJSON* root = cJSON_CreateObject();
    if (!root) return false;
    cJSON_AddStringToObject(root, "session_id", session_id_.c_str());
    cJSON_AddStringToObject(root, "type", "listen");
    cJSON_AddStringToObject(root, "state", "detect");
    cJSON_AddStringToObject(root, "text", word.c_str());
    char* raw = cJSON_PrintUnformatted(root);
    bool ok = raw && SendText(raw);
    cJSON_free(raw);
    cJSON_Delete(root);
    return ok;
}

bool XiaozhiProtocol::SendMcpMessage(const std::string& jsonrpcPayload) {
    cJSON* payload = cJSON_Parse(jsonrpcPayload.c_str());
    if (!payload) return false;
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "session_id", session_id_.c_str());
    cJSON_AddStringToObject(root, "type", "mcp");
    cJSON_AddItemToObject(root, "payload", payload);
    char* raw = cJSON_PrintUnformatted(root);
    bool ok = raw && SendText(raw);
    cJSON_free(raw);
    cJSON_Delete(root);
    return ok;
}

int XiaozhiProtocol::Run() { return ws_.Run(); }

void XiaozhiProtocol::Close() { ws_.Close(); }

}  // namespace agent
}  // namespace zhi
