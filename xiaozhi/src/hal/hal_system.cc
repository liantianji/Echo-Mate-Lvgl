#include "hal/hal_system.h"

#include <sys/utsname.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <cctype>
#include <string>

#include "hal/hal_log.h"

#define TAG "hsys"

namespace zhi {
namespace hal {

namespace {

std::string ReadInterfaceMac(const std::string& interface_name) {
    char path[320];
    snprintf(path, sizeof(path), "/sys/class/net/%s/address", interface_name.c_str());
    FILE* f = fopen(path, "r");
    if (!f) return "";
    char line[64] = {0};
    std::string result;
    if (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == ' ')) line[--n] = 0;
        if (strcmp(line, "00:00:00:00:00:00") != 0 &&
            strcmp(line, "ff:ff:ff:ff:ff:ff") != 0 && strstr(line, ":") != nullptr) {
            result = line;
        }
    }
    fclose(f);
    return result;
}

// 遍历 /sys/class/net, 返回第一个非回环且带 MAC 的网卡。
std::string SysfsMac() {
    // RV1106 同时暴露 usb0 和 wlan0。usb0 是调试网络，MAC 可能因启动时序
    // 变化；Wi-Fi MAC 才是产品设备的稳定身份。这里优先固定到 wlan0。
    const char* preferred[] = {"wlan0", "eth0"};
    for (const char* name : preferred) {
        std::string mac = ReadInterfaceMac(name);
        if (!mac.empty()) return mac;
    }

    DIR* d = opendir("/sys/class/net");
    if (!d) return "";
    std::string result;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] == '.') continue;
        if (strcmp(e->d_name, "lo") == 0) continue;
        char path[320];
        snprintf(path, sizeof(path), "/sys/class/net/%s/address", e->d_name);
        FILE* f = fopen(path, "r");
        if (!f) continue;
        char line[64] = {0};
        if (fgets(line, sizeof(line), f)) {
            size_t n = strlen(line);
            while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == ' ')) line[--n] = 0;
            // 过滤 "00:00:00:00:00:00" / "ff:ff:..."
            if (strcmp(line, "00:00:00:00:00:00") != 0 &&
                strcmp(line, "ff:ff:ff:ff:ff:ff") != 0 && strstr(line, ":") != nullptr) {
                result = line;
                fclose(f);
                break;
            }
        }
        fclose(f);
    }
    closedir(d);
    return result;
}

}  // namespace

bool GetPrimaryMac(uint8_t mac[6]) {
    std::string s = SysfsMac();
    if (s.empty()) return false;
    int vals[6];
    if (std::sscanf(s.c_str(), "%x:%x:%x:%x:%x:%x", &vals[0], &vals[1], &vals[2], &vals[3],
                    &vals[4], &vals[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; ++i) mac[i] = (uint8_t)vals[i];
    return true;
}

std::string GetPrimaryMacAddress() {
    uint8_t mac[6];
    if (!GetPrimaryMac(mac)) return "";
    char buf[13];
    snprintf(buf, sizeof(buf), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4],
             mac[5]);
    return std::string(buf);
}

std::string GetHostname(const std::string& fallback) {
    struct utsname un;
    if (uname(&un) == 0 && un.nodename[0]) return std::string(un.nodename);
    return fallback;
}

namespace {

std::string ReadMachineId() {
    const char* paths[] = {"/etc/machine-id", "/var/lib/dbus/machine-id"};
    for (const char* path : paths) {
        FILE* f = fopen(path, "r");
        if (!f) continue;
        char buf[128] = {0};
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        std::string id(buf, n);
        while (!id.empty() && std::isspace((unsigned char)id.back())) id.pop_back();
        size_t begin = 0;
        while (begin < id.size() && std::isspace((unsigned char)id[begin])) ++begin;
        id = id.substr(begin);
        if (id.size() < 32) continue;
        id.resize(32);
        bool valid = true;
        for (char c : id) {
            if (!std::isxdigit((unsigned char)c)) { valid = false; break; }
        }
        if (valid) return id;
    }
    return {};
}

std::string FormatUuid(std::string hex) {
    if (hex.size() < 32) hex.append(32 - hex.size(), '0');
    hex.resize(32);
    for (char& c : hex) c = (char)std::tolower((unsigned char)c);
    // 设置 RFC 4122 的版本和变体位，同时保留确定性的设备身份。
    hex[12] = '5';
    hex[16] = '8';
    return hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-" + hex.substr(12, 4) +
           "-" + hex.substr(16, 4) + "-" + hex.substr(20);
}

}  // namespace

std::string GetClientId() {
    std::string machine_id = ReadMachineId();
    if (!machine_id.empty()) return FormatUuid(machine_id);

    uint8_t mac[6] = {};
    if (GetPrimaryMac(mac)) {
        char hex[33];
        // 重复 MAC 以填充 UUID，不引入随机性。
        snprintf(hex, sizeof(hex), "%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], mac[0], mac[1], mac[2],
                 mac[3], mac[4], mac[5]);
        return FormatUuid(hex);
    }
    return FormatUuid("00000000000000000000000000000000");
}

std::string GetDeviceId(const std::string& fallback) {
    std::string mac = GetPrimaryMacAddress();
    if (!mac.empty()) return mac;
    return fallback;
}

}  // namespace hal
}  // namespace zhi
