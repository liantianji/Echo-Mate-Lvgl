#ifndef ZHI_EYE_OTA_OTA_CLIENT_H
#define ZHI_EYE_OTA_OTA_CLIENT_H

#include <string>

namespace zhi {
namespace ota {

struct OtaConfig {
    std::string ota_url;      // 如 https://api.tenclass.net/xiaozhi/ota/
    std::string device_id;    // 默认 MAC
    std::string client_id;
    std::string config_dir;   // 运行目录（存放令牌和密钥）。
    std::string system_info;  // CheckVersion() 的 POST 请求体（仿官方客户端）。
    // ESP32 官方固件可从 eFuse 读取 32 字节序列号；没有该硬件字段的平台留空，
    // 使用 Activation-Version=1 的普通动态码绑定流程。
    std::string serial_number;
};

struct CheckResult {
    bool ok = false;              // 请求和解析成功。
    bool has_websocket = false;   // 服务器给出了 WebSocket URL 和令牌（已绑定）。
    bool has_activation_code = false;  // 未绑定：有待显示和等待绑定的动态码。
    bool has_challenge = false;   // 已绑定待激活：服务器给出了 challenge。
    std::string ws_url;
    std::string ws_token;
    std::string activation_code;  // 绑定码（打印给用户）。
    std::string challenge;
    std::string message;
    int activation_timeout_ms = 0;
    int status = 0;
};

// 运行期用户设置。没有持久化值的字段保持默认值。
struct RuntimeSettings {
    int volume_percent = -1;
    bool muted = false;

    bool servo_enabled = false;
    int servo_min_angle = -30;
    int servo_max_angle = 30;
    int servo_start_angle = 0;

    std::string camera_device;
    std::string camera_format;
    int camera_width = 0;
    int camera_height = 0;
};

// CheckVersion()：向 OTA 服务器查询状态（带 Device-Id 等请求头）。
bool OtaCheckVersion(const OtaConfig& cfg, CheckResult* out);

// Activate()：拿到 challenge 后，用设备密钥计算 HMAC-SHA256 并 POST 到 /activate。
bool OtaActivate(const OtaConfig& cfg, const std::string& challenge, const std::string& secret_hex,
                 int* status);

// ---- 设备密钥（序列号）持久化 ----
// 生成或读取 32 字节随机密钥（hex64），保存到 <dir>/device_secret，首次启动时生成。
std::string LoadOrCreateSecret(const std::string& dir);

// ---- 服务器配置持久化（令牌）----
// 保存到 <dir>/xiaozhi_token.json：{ "url": ..., "token": ... }。
bool SaveServerConfig(const std::string& dir, const std::string& url, const std::string& token);
bool LoadServerConfig(const std::string& dir, std::string* url, std::string* token);
bool SaveRuntimeSettings(const std::string& dir, const RuntimeSettings& settings);
bool LoadRuntimeSettings(const std::string& dir, RuntimeSettings* settings);
// 仅清理本地会话，不向官方或自建服务发送解绑请求；device_secret 保持不变。
bool RemoveServerConfig(const std::string& dir);

}  // namespace ota
}  // namespace zhi

#endif  // ZHI_EYE_OTA_OTA_CLIENT_H
