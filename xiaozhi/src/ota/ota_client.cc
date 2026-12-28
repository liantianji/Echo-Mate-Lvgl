#include "ota/ota_client.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <errno.h>

#include <cstdio>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <map>
#include <vector>

#include <cJSON.h>
#include <mbedtls/md.h>

#include "config/app_config.h"
#include "hal/hal_log.h"
#include "ota/http_client.h"

#define TAG "ota"

namespace zhi {
namespace ota {

namespace {

std::string JoinPath(const std::string& dir, const std::string& name) {
    if (dir.empty() || dir.back() == '/') return dir + name;
    return dir + "/" + name;
}

std::map<std::string, std::string> BaseHeaders(const OtaConfig& cfg) {
    std::map<std::string, std::string> h;
    h["Activation-Version"] = cfg.serial_number.empty() ? "1" : "2";
    // 官方 OTA 校验 Device-Id 时要求标准 MAC 表示（六组十六进制字节）。
    // 运行时其余模块仍可使用无分隔符的设备 ID。
    std::string device_id = cfg.device_id;
    if (device_id.size() == 12) {
        bool hex = true;
        for (char c : device_id) {
            if (!std::isxdigit((unsigned char)c)) {
                hex = false;
                break;
            }
        }
        if (hex) {
            std::string mac;
            mac.reserve(17);
            for (size_t i = 0; i < device_id.size(); i += 2) {
                if (!mac.empty()) mac += ':';
                mac += device_id.substr(i, 2);
            }
            for (char& c : mac) c = (char)std::tolower((unsigned char)c);
            device_id = mac;
        }
    }
    h["Device-Id"] = device_id;
    h["Client-Id"] = cfg.client_id;
    if (!cfg.serial_number.empty()) h["Serial-Number"] = cfg.serial_number;
    h["Content-Type"] = "application/json";
    h["Accept-Language"] = "zh-CN";
    h["User-Agent"] = "ZhiBot/0.1";
    return h;
}

std::string HmacSha256Hex(const uint8_t* key, size_t keylen, const uint8_t* data, size_t datalen) {
    uint8_t out[32];
    const mbedtls_md_info_t* info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    mbedtls_md_setup(&ctx, info, 1);  // HMAC
    mbedtls_md_hmac_starts(&ctx, key, keylen);
    mbedtls_md_hmac_update(&ctx, data, datalen);
    mbedtls_md_hmac_finish(&ctx, out);
    mbedtls_md_free(&ctx);

    char hex[65];
    for (int i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02x", out[i]);
    hex[64] = 0;
    return std::string(hex);
}

bool FillRandom(uint8_t* data, size_t len) {
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, data + off, len - off);
        if (n > 0) off += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else break;
    }
    close(fd);
    return off == len;
}

bool EnsureDirectory(const std::string& dir);

bool WriteAll(int fd, const void* data, size_t len) {
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, bytes + off, len - off);
        if (n > 0) off += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else break;
    }
    return off == len;
}

std::string ParentDirectory(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return ".";
    if (slash == 0) return "/";
    return path.substr(0, slash);
}

bool SyncDirectory(const std::string& directory) {
#ifdef O_DIRECTORY
    const int fd = open(directory.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY);
#else
    const int fd = open(directory.c_str(), O_RDONLY | O_CLOEXEC);
#endif
    if (fd < 0) return false;
    const bool ok = fsync(fd) == 0;
    close(fd);
    return ok;
}

// 写入临时文件后再 rename，避免掉电或进程崩溃时留下截断的 JSON。保留一份
// .bak 供启动时恢复，适合 RV1106 上可能较脆弱的闪存文件系统。
bool AtomicWritePrivateFile(const std::string& path, const void* data, size_t len) {
    const std::string parent = ParentDirectory(path);
    if (!EnsureDirectory(parent)) return false;

    std::string temporary = path + ".tmp.XXXXXX";
    std::vector<char> name(temporary.begin(), temporary.end());
    name.push_back('\0');
    const int fd = mkstemp(name.data());
    if (fd < 0) return false;
    bool ok = fchmod(fd, 0600) == 0 && WriteAll(fd, data, len) && fsync(fd) == 0;
    if (close(fd) != 0) ok = false;
    if (!ok) {
        unlink(name.data());
        return false;
    }

    const std::string backup = path + ".bak";
    // 旧文件不存在时 rename 返回 ENOENT；其他错误表示目标不可用。
    if (rename(path.c_str(), backup.c_str()) != 0 && errno != ENOENT) {
        unlink(name.data());
        return false;
    }
    if (rename(name.data(), path.c_str()) != 0) {
        // 尽力恢复旧配置；失败时保留 .bak，启动加载仍可恢复。
        if (access(path.c_str(), F_OK) != 0) rename(backup.c_str(), path.c_str());
        unlink(name.data());
        return false;
    }
    // 目录 fsync 让 rename 在掉电后也持久化。某些伪文件系统不支持 fsync，
    // 此时文件本身已经完整写入，不能把保存结果误报为失败。
    if (!SyncDirectory(parent)) {
        ZI_LOGW(TAG, "配置文件已写入但目录同步失败：%s", parent.c_str());
    }
    return true;
}

bool ReadFile(const std::string& path, std::string* out, size_t max_size) {
    if (!out) return false;
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) > max_size) {
        close(fd);
        return false;
    }
    out->clear();
    out->reserve(static_cast<size_t>(st.st_size));
    char buf[512];
    while (true) {
        const ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) out->append(buf, static_cast<size_t>(n));
        else if (n == 0) break;
        else if (errno == EINTR) continue;
        else {
            close(fd);
            return false;
        }
    }
    close(fd);
    return true;
}

// 首次启动时创建配置目录树。默认的 /data/zhibot 目录不保证在全新的 rootfs
// 中存在，自定义路径也可能包含多个缺失的父目录。
bool EnsureDirectory(const std::string& dir) {
    if (dir.empty() || dir == ".") return true;

    std::string path;
    size_t pos = 0;
    if (dir[0] == '/') {
        path = "/";
        pos = 1;
    }
    while (pos <= dir.size()) {
        size_t slash = dir.find('/', pos);
        std::string part = dir.substr(pos, slash == std::string::npos ? std::string::npos
                                                                       : slash - pos);
        if (!part.empty() && part != ".") {
            if (!path.empty() && path.back() != '/') path.push_back('/');
            path += part;

            struct stat st;
            if (stat(path.c_str(), &st) == 0) {
                if (!S_ISDIR(st.st_mode)) return false;
            } else if (errno == ENOENT) {
                if (mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) return false;
            } else {
                return false;
            }
        }
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    return true;
}

std::vector<uint8_t> HexToBytes(const std::string& hex) {
    std::vector<uint8_t> out;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        unsigned int v;
        if (sscanf(hex.substr(i, 2).c_str(), "%02x", &v) != 1) break;
        out.push_back((uint8_t)v);
    }
    return out;
}

}  // namespace

std::string LoadOrCreateSecret(const std::string& dir) {
    if (!EnsureDirectory(dir)) {
        ZI_LOGE(TAG, "无法创建配置目录：%s", dir.c_str());
        return "";
    }
    const std::string path = JoinPath(dir, DEVICE_SECRET_FILE);
    const std::string candidates[] = {path, path + ".bak"};
    for (const std::string& candidate : candidates) {
        std::string contents;
        if (!ReadFile(candidate, &contents, 128)) continue;
        while (!contents.empty() &&
               (contents.back() == '\n' || contents.back() == '\r' || contents.back() == ' ' ||
                contents.back() == '\t')) {
            contents.pop_back();
        }
        if (contents.size() == 64) {
            bool hex = true;
            for (char c : contents) {
                if (!std::isxdigit(static_cast<unsigned char>(c))) {
                    hex = false;
                    break;
                }
            }
            if (hex) return contents;
        }
    }
    // 设备身份密钥必须来自系统熵；获取失败时不生成可预测密钥。
    uint8_t raw[32];
    if (!FillRandom(raw, sizeof(raw))) {
        ZI_LOGE(TAG, "无法读取 /dev/urandom 生成设备密钥");
        return "";
    }
    char hex[65];
    for (int i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02x", raw[i]);
    hex[64] = 0;
    std::string secret(hex);
    secret += '\n';
    if (!AtomicWritePrivateFile(path, secret.data(), secret.size())) {
        ZI_LOGE(TAG, "无法保存设备密钥：%s", path.c_str());
        return "";
    }
    ZI_LOGW(TAG, "已生成设备密钥：%s", path.c_str());
    return std::string(hex);
}

bool SaveServerConfig(const std::string& dir, const std::string& url, const std::string& token) {
    if (!EnsureDirectory(dir)) {
        ZI_LOGE(TAG, "无法创建配置目录：%s", dir.c_str());
        return false;
    }
    cJSON* root = cJSON_CreateObject();
    if (!root) return false;
    cJSON_AddStringToObject(root, "url", url.c_str());
    cJSON_AddStringToObject(root, "token", token.c_str());
    char* s = cJSON_PrintUnformatted(root);
    std::string json = s ? s : "{}";
    cJSON_free(s);
    cJSON_Delete(root);

    std::string path = JoinPath(dir, XIAOZHI_TOKEN_FILE);
    if (!AtomicWritePrivateFile(path, json.data(), json.size())) return false;
    ZI_LOGI(TAG, "已保存服务器配置：%s", path.c_str());
    return true;
}

bool LoadServerConfig(const std::string& dir, std::string* url, std::string* token) {
    if (!url || !token) return false;
    const std::string path = JoinPath(dir, XIAOZHI_TOKEN_FILE);
    const std::string backup = path + ".bak";
    const std::string candidates[] = {path, backup};
    for (const std::string& candidate : candidates) {
        std::string buf;
        if (!ReadFile(candidate, &buf, 64 * 1024)) continue;
        cJSON* root = cJSON_Parse(buf.c_str());
        if (!root) {
            ZI_LOGW(TAG, "配置文件 JSON 无效，尝试备份：%s", candidate.c_str());
            continue;
        }
        const cJSON* u = cJSON_GetObjectItem(root, "url");
        const cJSON* t = cJSON_GetObjectItem(root, "token");
        const bool ok = cJSON_IsString(u) && cJSON_IsString(t) && u->valuestring &&
                        t->valuestring && *u->valuestring && *t->valuestring;
        if (ok) {
            *url = u->valuestring;
            *token = t->valuestring;
        }
        cJSON_Delete(root);
        if (ok) return true;
    }
    return false;
}

bool SaveRuntimeSettings(const std::string& dir, const RuntimeSettings& settings) {
    if (!EnsureDirectory(dir)) return false;
    cJSON* root = cJSON_CreateObject();
    if (!root) return false;
    cJSON_AddNumberToObject(root, "version", 2);
    cJSON_AddNumberToObject(root, "volume_percent", settings.volume_percent);
    cJSON_AddBoolToObject(root, "muted", settings.muted);
    cJSON_AddBoolToObject(root, "servo_enabled", settings.servo_enabled);
    cJSON_AddNumberToObject(root, "servo_min_angle", settings.servo_min_angle);
    cJSON_AddNumberToObject(root, "servo_max_angle", settings.servo_max_angle);
    cJSON_AddNumberToObject(root, "servo_start_angle", settings.servo_start_angle);
    cJSON_AddStringToObject(root, "camera_device", settings.camera_device.c_str());
    cJSON_AddStringToObject(root, "camera_format", settings.camera_format.c_str());
    cJSON_AddNumberToObject(root, "camera_width", settings.camera_width);
    cJSON_AddNumberToObject(root, "camera_height", settings.camera_height);
    char* text = cJSON_PrintUnformatted(root);
    const std::string json = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(root);
    const std::string path = JoinPath(dir, XIAOZHI_SETTINGS_FILE);
    return AtomicWritePrivateFile(path, json.data(), json.size());
}

bool LoadRuntimeSettings(const std::string& dir, RuntimeSettings* settings) {
    if (!settings) return false;
    const std::string path = JoinPath(dir, XIAOZHI_SETTINGS_FILE);
    const std::string candidates[] = {path, path + ".bak"};
    for (const std::string& candidate : candidates) {
        std::string buf;
        if (!ReadFile(candidate, &buf, 64 * 1024)) continue;
        cJSON* root = cJSON_Parse(buf.c_str());
        if (!root) continue;

        bool any = false;
        const cJSON* volume = cJSON_GetObjectItem(root, "volume_percent");
        const bool valid_volume = cJSON_IsNumber(volume) && volume->valuedouble >= 0 &&
                                  volume->valuedouble <= 100;
        if (valid_volume) {
            settings->volume_percent = static_cast<int>(volume->valuedouble);
            any = true;
        }
        const cJSON* muted = cJSON_GetObjectItem(root, "muted");
        if (cJSON_IsBool(muted)) {
            settings->muted = cJSON_IsTrue(muted);
            any = true;
        }

        const cJSON* servo_enabled = cJSON_GetObjectItem(root, "servo_enabled");
        if (cJSON_IsBool(servo_enabled)) {
            settings->servo_enabled = cJSON_IsTrue(servo_enabled);
            any = true;
        }
        const auto load_angle = [&](const char* name, int* output) {
            const cJSON* value = cJSON_GetObjectItem(root, name);
            if (!cJSON_IsNumber(value) || value->valuedouble < -360 ||
                value->valuedouble > 360) {
                return false;
            }
            *output = static_cast<int>(value->valuedouble);
            any = true;
            return true;
        };
        load_angle("servo_min_angle", &settings->servo_min_angle);
        load_angle("servo_max_angle", &settings->servo_max_angle);
        load_angle("servo_start_angle", &settings->servo_start_angle);

        const cJSON* camera_device = cJSON_GetObjectItem(root, "camera_device");
        const cJSON* camera_format = cJSON_GetObjectItem(root, "camera_format");
        if (cJSON_IsString(camera_device)) {
            settings->camera_device = camera_device->valuestring;
            any = true;
        }
        if (cJSON_IsString(camera_format)) {
            settings->camera_format = camera_format->valuestring;
            any = true;
        }
        const auto load_dimension = [&](const char* name, int* output) {
            const cJSON* value = cJSON_GetObjectItem(root, name);
            if (!cJSON_IsNumber(value) || value->valuedouble < 0 ||
                value->valuedouble > 8192) {
                return false;
            }
            *output = static_cast<int>(value->valuedouble);
            any = true;
            return true;
        };
        load_dimension("camera_width", &settings->camera_width);
        load_dimension("camera_height", &settings->camera_height);

        cJSON_Delete(root);
        if (any) return true;
    }
    return false;
}

bool RemoveServerConfig(const std::string& dir) {
    bool ok = true;
    bool removed = false;
    const std::string path = JoinPath(dir, XIAOZHI_TOKEN_FILE);
    const std::string candidates[] = {path, path + ".bak"};
    for (const std::string& candidate : candidates) {
        if (unlink(candidate.c_str()) == 0) {
            ZI_LOGI(TAG, "已删除本地服务器配置：%s", candidate.c_str());
            removed = true;
        } else if (errno != ENOENT) {
            ZI_LOGE(TAG, "删除本地服务器配置失败：%s：%s", candidate.c_str(), strerror(errno));
            ok = false;
        }
    }
    if (removed && !SyncDirectory(ParentDirectory(path))) {
        ZI_LOGW(TAG, "绑定文件已删除但目录同步失败：%s", ParentDirectory(path).c_str());
    }
    return ok;
}

bool OtaCheckVersion(const OtaConfig& cfg, CheckResult* out) {
    if (!out || cfg.ota_url.empty()) return false;
    std::string url = cfg.ota_url;
    if (url.back() != '/') url += "/";

    zhi::ota::HttpResponse resp;
    // 官方 OTA CheckVersion 使用带系统信息的 POST；没有 body 时才回退 GET，
    // 便于兼容简单的自建 OTA 服务。
    bool request_ok = cfg.system_info.empty()
                          ? zhi::ota::HttpClient::Get(url, BaseHeaders(cfg), &resp)
                          : zhi::ota::HttpClient::Post(url, BaseHeaders(cfg), cfg.system_info, &resp);
    if (!request_ok) {
        ZI_LOGE(TAG, "检查版本的 HTTP 请求失败");
        return false;
    }
    out->status = resp.status;
    if (resp.status != 200 || resp.body.empty()) {
        ZI_LOGE(TAG, "检查版本失败：状态码=%d 响应体=%s", resp.status, resp.body.c_str());
        return false;
    }

    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (!root) {
        ZI_LOGE(TAG, "检查版本失败：JSON 无效");
        return false;
    }
    cJSON* activation = cJSON_GetObjectItem(root, "activation");
    if (cJSON_IsObject(activation)) {
        const cJSON* m = cJSON_GetObjectItem(activation, "message");
        if (cJSON_IsString(m)) out->message = m->valuestring;
        const cJSON* code = cJSON_GetObjectItem(activation, "code");
        if (cJSON_IsString(code)) { out->activation_code = code->valuestring; out->has_activation_code = true; }
        const cJSON* ch = cJSON_GetObjectItem(activation, "challenge");
        if (cJSON_IsString(ch)) { out->challenge = ch->valuestring; out->has_challenge = true; }
        const cJSON* to = cJSON_GetObjectItem(activation, "timeout_ms");
        if (cJSON_IsNumber(to)) out->activation_timeout_ms = to->valueint;
    }

    cJSON* websocket = cJSON_GetObjectItem(root, "websocket");
    if (cJSON_IsObject(websocket)) {
        const cJSON* u = cJSON_GetObjectItem(websocket, "url");
        const cJSON* t = cJSON_GetObjectItem(websocket, "token");
        if (cJSON_IsString(u) && cJSON_IsString(t)) {
            out->ws_url = u->valuestring;
            out->ws_token = t->valuestring;
            out->has_websocket = true;
        }
    }

    cJSON_Delete(root);
    out->ok = true;
    return true;
}

bool OtaActivate(const OtaConfig& cfg, const std::string& challenge, const std::string& secret_hex,
                 int* status) {
    std::string url = cfg.ota_url;
    if (url.empty()) return false;
    if (url.back() != '/') url += "/activate";
    else url += "activate";

    if (!challenge.empty() && strcmp(challenge.c_str(), "null") == 0) return false;

    if (!status) return false;
    std::string body = "{}";
    if (!cfg.serial_number.empty()) {
        // ESP32 有 eFuse 序列号时，才使用设备密钥对 challenge 做 HMAC。
        std::vector<uint8_t> key = HexToBytes(secret_hex);
        if (key.size() != 32) return false;
        std::string hmac = HmacSha256Hex(key.data(), key.size(),
                                         (const uint8_t*)challenge.data(), challenge.size());

        cJSON* payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "algorithm", "hmac-sha256");
        cJSON_AddStringToObject(payload, "serial_number", cfg.serial_number.c_str());
        cJSON_AddStringToObject(payload, "challenge", challenge.c_str());
        cJSON_AddStringToObject(payload, "hmac", hmac.c_str());
        char* s = cJSON_PrintUnformatted(payload);
        body = s ? s : "{}";
        cJSON_free(s);
        cJSON_Delete(payload);
    }

    zhi::ota::HttpResponse resp;
    if (!zhi::ota::HttpClient::Post(url, BaseHeaders(cfg), body, &resp)) {
        ZI_LOGE(TAG, "激活请求的 HTTP 访问失败");
        return false;
    }
    *status = resp.status;
    if (resp.status == 202) {  // 已收到, 等待
        return true;
    }
    if (resp.status != 200) {
        ZI_LOGE(TAG, "激活失败：状态码=%d 响应体=%s", resp.status, resp.body.c_str());
        return false;
    }
    return true;
}

}  // namespace ota
}  // namespace zhi
