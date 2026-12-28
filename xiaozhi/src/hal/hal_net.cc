#include "hal/hal_net.h"

#include <netdb.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/wait.h>

#include <ifaddrs.h>
#include <netinet/in.h>

#include <arpa/inet.h>

#include <cstdio>
#include <cerrno>
#include <cstring>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <fstream>
#include <fcntl.h>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <cstdlib>
#include <thread>
#include <utility>
#include <vector>

#include "hal/hal_log.h"

#define TAG "hnet"

namespace zhi {
namespace hal {

namespace {

bool CommandExists(const char* command) {
    if (!command || !*command) return false;
    const std::string probe = "command -v " + std::string(command) + " >/dev/null 2>&1";
    return std::system(probe.c_str()) == 0;
}

std::string ShellQuote(const std::string& value) {
    std::string quoted("'");
    for (char c : value) {
        if (c == '\'') quoted += "'\\''";
        else quoted += c;
    }
    quoted += '\'';
    return quoted;
}

bool IsSafeWpaText(const std::string& value) {
    return value.find('\0') == std::string::npos && value.find('\r') == std::string::npos &&
           value.find('\n') == std::string::npos;
}

bool IsHexPsk(const std::string& value) {
    if (value.size() != 64) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return std::isxdigit(c) != 0;
    });
}

std::string WpaConfigValue(const std::string& value) {
    std::string quoted("\"");
    quoted.reserve(value.size() + 2);
    for (char c : value) {
        if (c == '\\' || c == '"') quoted += '\\';
        quoted += c;
    }
    quoted += '"';
    return quoted;
}

std::string WpaPskValue(const std::string& value) {
    return IsHexPsk(value) ? value : WpaConfigValue(value);
}

bool EnsureDirectoryRecursive(const std::string& path) {
    if (path.empty()) return false;
    size_t start = path[0] == '/' ? 1 : 0;
    while (start <= path.size()) {
        const size_t slash = path.find('/', start);
        const size_t end = slash == std::string::npos ? path.size() : slash;
        if (end > 0) {
            const std::string part = path.substr(0, end);
            if (::mkdir(part.c_str(), 0755) != 0 && errno != EEXIST) return false;
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return true;
}

std::string ParentDirectory(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return {};
    if (slash == 0) return "/";
    return path.substr(0, slash);
}

bool WriteAll(int fd, const std::string& contents) {
    const char* data = contents.data();
    size_t remaining = contents.size();
    while (remaining > 0) {
        const ssize_t written = ::write(fd, data, remaining);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        data += written;
        remaining -= static_cast<size_t>(written);
    }
    return true;
}

bool SyncDirectory(const std::string& directory) {
#ifdef O_DIRECTORY
    const int fd = ::open(directory.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY);
#else
    const int fd = ::open(directory.c_str(), O_RDONLY | O_CLOEXEC);
#endif
    if (fd < 0) return false;
    const bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
}

bool AtomicWriteFile(const std::string& path, const std::string& contents, std::string* error) {
    const std::string parent = ParentDirectory(path);
    if (!parent.empty() && !EnsureDirectoryRecursive(parent)) {
        if (error) *error = "无法创建 Wi-Fi 配置目录";
        return false;
    }

    std::string temporary = path + ".tmp.XXXXXX";
    std::vector<char> name(temporary.begin(), temporary.end());
    name.push_back('\0');
    const int fd = ::mkstemp(name.data());
    if (fd < 0) {
        if (error) *error = "无法创建 Wi-Fi 临时配置";
        return false;
    }

    bool ok = ::fchmod(fd, 0600) == 0 && WriteAll(fd, contents) && ::fsync(fd) == 0;
    const int close_result = ::close(fd);
    if (close_result != 0) ok = false;
    if (ok && ::rename(name.data(), path.c_str()) != 0) ok = false;
    if (!ok) {
        ::unlink(name.data());
        if (error) *error = "无法保存 Wi-Fi 配置";
        return false;
    }
    if (!parent.empty() && !SyncDirectory(parent)) {
        // 文件本身已 fsync；某些伪文件系统不允许目录 fsync，不能把这类
        // 环境误报成保存失败，但记录下来便于板端排查掉电一致性。
        ZI_LOGW(TAG, "Wi-Fi 配置已写入但目录同步失败：%s", parent.c_str());
    }
    return true;
}

pid_t SpawnProcess(const std::string& executable, const std::vector<std::string>& arguments) {
    if (executable.empty()) return -1;
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 2);
    argv.push_back(const_cast<char*>(executable.c_str()));
    for (const std::string& argument : arguments)
        argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (executable.find('/') == std::string::npos) {
            ::execvp(executable.c_str(), argv.data());
        } else {
            ::execv(executable.c_str(), argv.data());
        }
        _exit(127);
    }
    return pid;
}

void StopProcess(pid_t* pid) {
    if (!pid || *pid <= 0) return;
    const pid_t child = *pid;
    *pid = -1;
    if (::kill(child, SIGTERM) != 0 && errno != ESRCH) {
        ZI_LOGW(TAG, "停止网络子进程失败 pid=%ld errno=%d", static_cast<long>(child), errno);
    }
    for (int i = 0; i < 20; ++i) {
        const pid_t result = ::waitpid(child, nullptr, WNOHANG);
        if (result == child || (result < 0 && errno == ECHILD)) return;
        if (result < 0 && errno != EINTR) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ::kill(child, SIGKILL);
    while (::waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
    }
}

bool SetInterfaceUp(const std::string& interface_name, bool up) {
    if (interface_name.empty()) return false;
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return false;
    struct ifreq request = {};
    std::snprintf(request.ifr_name, sizeof(request.ifr_name), "%s", interface_name.c_str());
    bool ok = ::ioctl(fd, SIOCGIFFLAGS, &request) == 0;
    if (ok) {
        const short flags = request.ifr_flags;
        const bool is_up = (flags & IFF_UP) != 0;
        if (is_up != up) {
            request.ifr_flags = up ? static_cast<short>(flags | IFF_UP)
                                   : static_cast<short>(flags & ~IFF_UP);
            ok = ::ioctl(fd, SIOCSIFFLAGS, &request) == 0;
        }
    }
    ::close(fd);
    return ok;
}

bool RunCommand(const std::string& command, std::string* output) {
    if (!output) return false;
    FILE* pipe = popen(command.c_str(), "r");
    if (!pipe) return false;
    output->clear();
    char buffer[512];
    while (fgets(buffer, sizeof(buffer), pipe)) output->append(buffer);
    const int status = pclose(pipe);
    return status == 0;
}

void ClearInterfaceNetwork(const WifiControllerConfig& config) {
    if (config.interface_name.empty()) return;
    std::string output;
    const std::string interface_name = ShellQuote(config.interface_name);
    const std::string ip = ShellQuote(config.ip);
    if (!config.ip.empty()) {
        RunCommand(ip + " addr flush dev " + interface_name + " 2>/dev/null", &output);
        RunCommand(ip + " route flush dev " + interface_name + " 2>/dev/null", &output);
    }
    if (!config.ifconfig.empty()) {
        RunCommand(ShellQuote(config.ifconfig) + " " + interface_name +
                       " 0.0.0.0 2>/dev/null",
                   &output);
    }
}

std::string Trim(std::string value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) value.pop_back();
    size_t first = 0;
    while (first < value.size() && std::isspace(static_cast<unsigned char>(value[first]))) ++first;
    return value.substr(first);
}

bool WpaCommandSucceeded(const std::string& command, std::string* output) {
    if (!RunCommand(command, output)) return false;
    return Trim(*output).find("FAIL") == std::string::npos;
}

std::string WpaCliBase(const std::string& executable, const std::string& ctrl_dir,
                       const std::string& interface_name) {
    std::string command = ShellQuote(executable);
    if (!ctrl_dir.empty()) command += " -p " + ShellQuote(ctrl_dir);
    command += " -i " + ShellQuote(interface_name);
    return command;
}

struct WpaLinkStatus {
    bool control_ready = false;
    bool completed = false;
    std::string ssid;
};

WpaLinkStatus QueryWpaLinkStatus(const std::string& executable, const std::string& ctrl_dir,
                                 const std::string& interface_name) {
    WpaLinkStatus status;
    if (executable.empty() || interface_name.empty()) return status;
    std::string output;
    if (!RunCommand(WpaCliBase(executable, ctrl_dir, interface_name) +
                        " status 2>/dev/null",
                    &output))
        return status;

    status.control_ready = true;
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        if (line.rfind("wpa_state=", 0) == 0) {
            status.completed = Trim(line.substr(10)) == "COMPLETED";
        } else if (line.rfind("ssid=", 0) == 0) {
            status.ssid = Trim(line.substr(5));
        }
    }
    return status;
}

std::string WpaCliSsid(const std::string& interface_name) {
    if (interface_name.empty()) return {};
    std::string output;
    const std::string command =
        WpaCliBase("wpa_cli", "/var/run/wpa_supplicant", interface_name) +
        " status 2>/dev/null";
    if (!RunCommand(command, &output)) return {};
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        if (line.rfind("ssid=", 0) == 0) return Trim(line.substr(5));
    }
    return {};
}

std::string FindWirelessInterface() {
    if (CommandExists("iw")) {
        std::string output;
        if (RunCommand("iw dev 2>/dev/null", &output)) {
            std::istringstream stream(output);
            std::string line;
            while (std::getline(stream, line)) {
                line = Trim(line);
                if (line.rfind("Interface ", 0) == 0) return Trim(line.substr(10));
            }
        }
    }
    std::ifstream wireless("/proc/net/wireless");
    std::string line;
    while (std::getline(wireless, line)) {
        const size_t colon = line.find(':');
        if (colon != std::string::npos) return Trim(line.substr(0, colon));
    }
    return {};
}

bool ParsePort(const std::string& text, uint16_t* port) {
    if (!port || text.empty()) return false;
    char* end = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0' || value < 1 || value > 65535) return false;
    *port = static_cast<uint16_t>(value);
    return true;
}

bool ParseTcpEndpoint(const std::string& url, std::string* host, uint16_t* port) {
    if (!host || !port) return false;
    std::string rest;
    uint16_t default_port = 0;
    if (url.rfind("wss://", 0) == 0) {
        rest = url.substr(6);
        default_port = 443;
    } else if (url.rfind("ws://", 0) == 0) {
        rest = url.substr(5);
        default_port = 80;
    } else if (url.rfind("https://", 0) == 0) {
        rest = url.substr(8);
        default_port = 443;
    } else if (url.rfind("http://", 0) == 0) {
        rest = url.substr(7);
        default_port = 80;
    } else {
        return false;
    }

    const size_t slash = rest.find('/');
    const std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    if (authority.empty()) return false;

    const size_t closing_bracket = authority.find(']');
    if (closing_bracket != std::string::npos) {
        if (authority[0] != '[' || closing_bracket <= 1) return false;
        *host = authority.substr(1, closing_bracket - 1);
        if (closing_bracket + 1 == authority.size()) {
            *port = default_port;
        } else if (authority[closing_bracket + 1] == ':') {
            if (!ParsePort(authority.substr(closing_bracket + 2), port)) return false;
        } else {
            return false;
        }
    } else {
        const size_t colon = authority.rfind(':');
        if (colon == std::string::npos) {
            *host = authority;
            *port = default_port;
        } else {
            if (authority.find(':') != colon) return false;
            *host = authority.substr(0, colon);
            if (!ParsePort(authority.substr(colon + 1), port)) return false;
        }
    }

    return !host->empty() && host->find_first_of("\r\n") == std::string::npos;
}

}  // namespace

WifiController::WifiController(const WifiControllerConfig& config, StatusCallback callback)
    : config_(config), callback_(std::move(callback)), enabled_(config.enabled) {
    status_.enabled = enabled_;
    status_.phase = enabled_ ? "STARTING" : "DISABLED";
}

WifiController::~WifiController() { Stop(); }

bool WifiController::Start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) return true;
    stop_requested_ = false;
    started_ = true;
    try {
        thread_ = std::thread([this] { Run(); });
    } catch (...) {
        started_ = false;
        return false;
    }
    return true;
}

void WifiController::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_) return;
        stop_requested_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    started_ = false;
}

void WifiController::SetEnabled(bool enabled) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_ = enabled;
        restart_requested_ = enabled;
        status_.enabled = enabled;
        if (!enabled) {
            status_.phase = "DISABLED";
            status_.error.clear();
        }
    }
    cv_.notify_all();
}

bool WifiController::IsEnabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return enabled_;
}

WifiControllerStatus WifiController::Status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

void WifiController::PublishStatus(const char* phase, const std::string& error) {
    WifiControllerStatus next;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        next.enabled = enabled_;
    }
    next.phase = phase ? phase : "STARTING";
    next.error = error;
    next.network = GetNetworkStatus();
    if (next.network.interface_name != config_.interface_name) {
        next.network = NetworkStatus{};
    }

    const WpaLinkStatus link =
        QueryWpaLinkStatus(config_.wpa_cli, config_.ctrl_dir, config_.interface_name);
    if (!next.enabled || !link.control_ready || !link.completed) {
        // DHCP may leave a previous address behind while wpa_supplicant is
        // still associating. Treat the link as offline until WPA completes.
        next.network = NetworkStatus{};
    } else if (!link.ssid.empty()) {
        next.network.ssid = link.ssid;
    }

    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const WifiControllerStatus& previous = status_;
        changed = previous.enabled != next.enabled || previous.phase != next.phase ||
                  previous.error != next.error ||
                  previous.network.online != next.network.online ||
                  previous.network.interface_name != next.network.interface_name ||
                  previous.network.ip_address != next.network.ip_address ||
                  previous.network.ssid != next.network.ssid ||
                  previous.network.signal_percent != next.network.signal_percent;
        status_ = next;
    }
    if (changed && callback_) callback_(next);
    cv_.notify_all();
}

void WifiController::StopChildren() {
    StopProcess(&udhcpc_pid_);
    StopProcess(&wpa_pid_);
}

bool WifiController::RestartChildren() {
    StopChildren();
    if (owns_link_) ResetInterface();
    owns_link_ = false;
    return true;
}

void WifiController::ResetInterface() {
    ClearInterfaceNetwork(config_);
    SetInterfaceUp(config_.interface_name, false);
}

bool WifiController::EnsureConfigFile(std::string* error) {
    if (config_.config_path.empty() || config_.ctrl_dir.empty()) {
        if (error) *error = "Wi-Fi 配置路径无效";
        return false;
    }
    if (!IsSafeWpaText(config_.config_path) || !IsSafeWpaText(config_.ctrl_dir)) {
        if (error) *error = "Wi-Fi 配置路径包含非法字符";
        return false;
    }
    if (!EnsureDirectoryRecursive(config_.ctrl_dir)) {
        if (error) *error = "无法创建 wpa_supplicant 控制目录";
        return false;
    }
    std::ifstream existing(config_.config_path);
    if (existing.good()) return true;

    const std::string contents =
        "ctrl_interface=" + config_.ctrl_dir + "\n"
        "ap_scan=1\n"
        "update_config=1\n";
    return AtomicWriteFile(config_.config_path, contents, error);
}

bool WifiController::WriteNetworkConfig(const std::string& ssid,
                                        const std::string& password,
                                        std::string* error) {
    if (ssid.empty()) {
        if (error) *error = "网络名称为空";
        return false;
    }
    if (!IsSafeWpaText(ssid) || !IsSafeWpaText(password)) {
        if (error) *error = "Wi-Fi 配置包含非法字符";
        return false;
    }
    if (!password.empty() && !IsHexPsk(password) &&
        (password.size() < 8 || password.size() > 63)) {
        if (error) *error = "Wi-Fi 密码长度无效";
        return false;
    }
    if (!EnsureConfigFile(error)) return false;

    std::string contents =
        "ctrl_interface=" + config_.ctrl_dir + "\n"
        "ap_scan=1\n"
        "update_config=1\n\n"
        "network={\n"
        "    ssid=" + WpaConfigValue(ssid) + "\n";
    if (password.empty()) {
        contents += "    key_mgmt=NONE\n";
    } else {
        contents += "    psk=" + WpaPskValue(password) + "\n"
                    "    key_mgmt=WPA-PSK\n";
    }
    contents += "}\n";
    return AtomicWriteFile(config_.config_path, contents, error);
}

bool WifiController::ApplyExternalNetwork(const std::string& ssid,
                                          const std::string& password,
                                          std::string* error) {
    if (ssid.empty()) {
        if (error) *error = "网络名称为空";
        return false;
    }
    if (!IsSafeWpaText(ssid) || !IsSafeWpaText(password)) {
        if (error) *error = "Wi-Fi 配置包含非法字符";
        return false;
    }
    if (!password.empty() && !IsHexPsk(password) &&
        (password.size() < 8 || password.size() > 63)) {
        if (error) *error = "Wi-Fi 密码长度无效";
        return false;
    }

    const std::string base =
        WpaCliBase(config_.wpa_cli, config_.ctrl_dir, config_.interface_name);
    std::string output;
    if (!WpaCommandSucceeded(base + " add_network 2>/dev/null", &output)) {
        if (error) *error = "wpa_cli 创建网络失败";
        return false;
    }
    const std::string id_text = Trim(output);
    char* end = nullptr;
    errno = 0;
    const long id = std::strtol(id_text.c_str(), &end, 10);
    if (errno != 0 || id < 0 || !end || *end != '\0') {
        if (error) *error = "wpa_cli 创建网络失败";
        return false;
    }

    const std::string network_id = std::to_string(id);
    const std::string quoted_ssid = ShellQuote(WpaConfigValue(ssid));
    if (!WpaCommandSucceeded(base + " set_network " + network_id + " ssid " +
                                 quoted_ssid + " 2>/dev/null",
                             &output)) {
        if (error) *error = "wpa_cli 设置网络名称失败";
        return false;
    }
    if (password.empty()) {
        if (!WpaCommandSucceeded(base + " set_network " + network_id +
                                     " key_mgmt NONE 2>/dev/null",
                                 &output)) {
            if (error) *error = "wpa_cli 设置开放网络失败";
            return false;
        }
    } else {
        const std::string quoted_psk = ShellQuote(WpaPskValue(password));
        if (!WpaCommandSucceeded(base + " set_network " + network_id + " psk " +
                                     quoted_psk + " 2>/dev/null",
                                 &output) ||
            !WpaCommandSucceeded(base + " set_network " + network_id +
                                     " key_mgmt WPA-PSK 2>/dev/null",
                                 &output)) {
            if (error) *error = "wpa_cli 设置 Wi-Fi 密码失败";
            return false;
        }
    }
    if (!WpaCommandSucceeded(base + " enable_network " + network_id + " 2>/dev/null",
                             &output) ||
        !WpaCommandSucceeded(base + " select_network " + network_id + " 2>/dev/null",
                             &output)) {
        if (error) *error = "wpa_cli 切换网络失败";
        return false;
    }

    // 系统 wpa_supplicant 使用它自己的启动配置文件；save_config 让动态选择在
    // 重启后仍然有效。即使系统配置只读，当前连接已经切换成功，/data 下的副本
    // 仍保留给应用自持有 wpa_supplicant 的回退路径。
    if (!WpaCommandSucceeded(base + " save_config 2>/dev/null", &output))
        ZI_LOGW(TAG, "系统 wpa_supplicant 配置只读，当前 Wi-Fi 已切换但未能保存");
    return true;
}

bool WifiController::WaitForControl(int timeout_ms, std::string* error) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max(1, timeout_ms));
    const std::string base =
        WpaCliBase(config_.wpa_cli, config_.ctrl_dir, config_.interface_name);
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_requested_ || !enabled_) {
                if (error) *error = enabled_ ? "Wi-Fi 控制器已停止" : "Wi-Fi 已关闭";
                return false;
            }
        }
        std::string output;
        if (RunCommand(base + " ping 2>/dev/null", &output) &&
            Trim(output).find("PONG") != std::string::npos)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (error) *error = "wpa_supplicant 控制接口未就绪";
    return false;
}

bool WifiController::WaitUntilOnline(int timeout_ms, const std::string& expected_ssid,
                                     std::string* error) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max(1, timeout_ms));
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_requested_) {
        if (!enabled_) break;
        if (status_.enabled && status_.network.online &&
            status_.network.interface_name == config_.interface_name &&
            (expected_ssid.empty() || status_.network.ssid == expected_ssid))
            return true;
        if (cv_.wait_until(lock, deadline) == std::cv_status::timeout) break;
    }
    if (error) {
        if (stop_requested_) {
            *error = "Wi-Fi 控制器已停止";
        } else if (!enabled_) {
            *error = "Wi-Fi 已关闭";
        } else {
            *error = "Wi-Fi 连接超时";
        }
    }
    return false;
}

bool WifiController::Scan(std::vector<WifiNetwork>* networks, std::string* error) {
    if (!networks) return false;
    networks->clear();
    if (!Start()) {
        if (error) *error = "Wi-Fi 控制器启动失败";
        return false;
    }

    std::lock_guard<std::mutex> command_lock(command_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_) {
            if (error) *error = "Wi-Fi 已关闭";
            return false;
        }
    }

    std::string output;
    const std::string base =
        WpaCliBase(config_.wpa_cli, config_.ctrl_dir, config_.interface_name);
    std::string control_error;
    if (!WaitForControl(5000, &control_error) ||
        !RunCommand(base + " scan >/dev/null 2>&1", &output)) {
        if (error) *error = "Wi-Fi 扫描失败";
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    if (!RunCommand(base + " scan_results 2>/dev/null", &output)) {
        if (error) *error = "Wi-Fi 扫描失败";
        return false;
    }

    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        if (line.empty() || line.find("bssid") == 0) continue;
        std::istringstream row(line);
        std::string bssid, frequency, signal, flags, ssid;
        if (!(row >> bssid >> frequency >> signal >> flags)) continue;
        std::getline(row, ssid);
        ssid = Trim(ssid);
        if (ssid.empty()) continue;
        WifiNetwork network;
        network.ssid = ssid;
        const int dbm = std::atoi(signal.c_str());
        network.signal_percent = std::max(0, std::min(100, (dbm + 100) * 2));
        network.secure = flags.find("[ESS]") == std::string::npos ||
                         flags.find("WPA") != std::string::npos;
        networks->push_back(std::move(network));
    }
    return true;
}

bool WifiController::Connect(const std::string& ssid, const std::string& password,
                             std::string* error) {
    if (!Start()) {
        if (error) *error = "Wi-Fi 控制器启动失败";
        return false;
    }
    std::lock_guard<std::mutex> command_lock(command_mutex_);
    if (!WriteNetworkConfig(ssid, password, error)) return false;

    // 已有系统 wpa_supplicant 时，reconfigure 只会重新读取它启动时的配置
    // 文件，未必是 config_.config_path。直接用控制接口选择新网络，避免 UI
    // 显示“连接成功”但链路仍停留在旧 SSID。
    const bool external_control = QueryWpaLinkStatus(
                                      config_.wpa_cli, config_.ctrl_dir,
                                      config_.interface_name)
                                      .control_ready;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_ = true;
        status_.enabled = true;
        status_.phase = "CONNECTING";
        status_.error.clear();
        status_.network = NetworkStatus{};
        restart_requested_ = !external_control;
    }
    cv_.notify_all();
    if (external_control) {
        std::string control_error;
        if (!WaitForControl(5000, &control_error) ||
            !ApplyExternalNetwork(ssid, password, &control_error)) {
            if (error) *error = control_error.empty() ? "Wi-Fi 连接失败" : control_error;
            PublishStatus("ERROR", error ? *error : "Wi-Fi 连接失败");
            return false;
        }
    }
    return WaitUntilOnline(config_.connect_timeout_ms, ssid, error);
}

void WifiController::Run() {
    try {
        RunLoop();
    } catch (const std::exception& exception) {
        RestartChildren();
        ZI_LOGE(TAG, "Wi-Fi 控制器异常：%s", exception.what());
        PublishStatus("ERROR", "Wi-Fi 控制器异常");
    } catch (...) {
        RestartChildren();
        ZI_LOGE(TAG, "Wi-Fi 控制器发生未知异常");
        PublishStatus("ERROR", "Wi-Fi 控制器异常");
    }
}

void WifiController::RunLoop() {
    std::string setup_error;
    bool setup_reported = false;
    const int interval_ms = std::max(100, config_.status_interval_ms);

    while (true) {
        bool stop = false;
        bool enabled = false;
        bool restart = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (enabled_) {
                cv_.wait_for(lock, std::chrono::milliseconds(interval_ms), [this] {
                    return stop_requested_ || restart_requested_ || !enabled_;
                });
            } else {
                cv_.wait_for(lock, std::chrono::milliseconds(interval_ms), [this] {
                    return stop_requested_ || restart_requested_ || enabled_;
                });
            }
            stop = stop_requested_;
            enabled = enabled_;
            restart = restart_requested_;
            restart_requested_ = false;
        }
        if (stop) break;

        if (!enabled) {
            if (external_wpa_) {
                std::string output;
                RunCommand(WpaCliBase(config_.wpa_cli, config_.ctrl_dir,
                                      config_.interface_name) +
                               " disconnect >/dev/null 2>&1",
                           &output);
                ClearInterfaceNetwork(config_);
                SetInterfaceUp(config_.interface_name, false);
            } else {
                RestartChildren();
            }
            PublishStatus("DISABLED");
            continue;
        }

        WpaLinkStatus existing = QueryWpaLinkStatus(
            config_.wpa_cli, config_.ctrl_dir, config_.interface_name);
        if (!external_wpa_ && wpa_pid_ <= 0 && existing.control_ready) {
            external_wpa_ = true;
            ZI_LOGI(TAG, "复用系统 wpa_supplicant 控制接口：%s",
                    config_.interface_name.c_str());
        }
        if (external_wpa_) {
            std::string command_error;
            if (restart) {
                SetInterfaceUp(config_.interface_name, true);
                const std::string base = WpaCliBase(
                    config_.wpa_cli, config_.ctrl_dir, config_.interface_name);
                if (!RunCommand(base + " reconfigure >/dev/null 2>&1", &command_error) ||
                    !RunCommand(base + " reconnect >/dev/null 2>&1", &command_error)) {
                    PublishStatus("ERROR", "Wi-Fi 配置重载失败");
                    continue;
                }
                existing = QueryWpaLinkStatus(
                    config_.wpa_cli, config_.ctrl_dir, config_.interface_name);
            }
            if (!existing.control_ready) {
                PublishStatus("WAIT_CONTROL", "等待系统 Wi-Fi 服务");
            } else {
                PublishStatus(existing.completed ? "ONLINE" : "ASSOCIATING");
            }
            continue;
        }
        if (restart) RestartChildren();

        if (!EnsureConfigFile(&setup_error)) {
            RestartChildren();
            if (!setup_reported || setup_error != Status().error) {
                PublishStatus("ERROR", setup_error);
                setup_reported = true;
            }
            continue;
        }
        setup_reported = false;

        if (::if_nametoindex(config_.interface_name.c_str()) == 0) {
            RestartChildren();
            PublishStatus("WAIT_INTERFACE", "未找到无线网卡");
            continue;
        }
        if (!SetInterfaceUp(config_.interface_name, true)) {
            RestartChildren();
            PublishStatus("ERROR", "无法启用无线网卡");
            continue;
        }
        owns_link_ = true;

        if (wpa_pid_ <= 0) {
            wpa_pid_ = SpawnProcess(config_.wpa_supplicant,
                                    {"-i", config_.interface_name, "-c", config_.config_path});
            if (wpa_pid_ <= 0) {
                RestartChildren();
                PublishStatus("ERROR", "wpa_supplicant 启动失败");
                continue;
            }
            ZI_LOGI(TAG, "已启动 wpa_supplicant pid=%ld interface=%s",
                    static_cast<long>(wpa_pid_), config_.interface_name.c_str());
        }
        if (udhcpc_pid_ <= 0) {
            udhcpc_pid_ = SpawnProcess(config_.udhcpc, {"-i", config_.interface_name});
            if (udhcpc_pid_ <= 0) {
                RestartChildren();
                PublishStatus("ERROR", "udhcpc 启动失败");
                continue;
            }
            ZI_LOGI(TAG, "已启动 udhcpc pid=%ld interface=%s",
                    static_cast<long>(udhcpc_pid_), config_.interface_name.c_str());
        }

        if (wpa_pid_ > 0) {
            const pid_t result = ::waitpid(wpa_pid_, nullptr, WNOHANG);
            if (result == wpa_pid_) {
                ZI_LOGW(TAG, "wpa_supplicant 已退出 pid=%ld", static_cast<long>(wpa_pid_));
                wpa_pid_ = -1;
                RestartChildren();
                PublishStatus("RESTARTING", "wpa_supplicant 已退出");
                continue;
            } else if (result < 0 && errno != EINTR) {
                wpa_pid_ = -1;
                RestartChildren();
                PublishStatus("RESTARTING", "无法检查 wpa_supplicant 状态");
                continue;
            }
        }
        if (udhcpc_pid_ > 0) {
            const pid_t result = ::waitpid(udhcpc_pid_, nullptr, WNOHANG);
            if (result == udhcpc_pid_) {
                ZI_LOGW(TAG, "udhcpc 已退出 pid=%ld", static_cast<long>(udhcpc_pid_));
                udhcpc_pid_ = -1;
                RestartChildren();
                PublishStatus("DHCP", "udhcpc 已退出，正在重试");
                continue;
            } else if (result < 0 && errno != EINTR) {
                udhcpc_pid_ = -1;
                RestartChildren();
                PublishStatus("DHCP", "无法检查 udhcpc 状态，正在重试");
                continue;
            }
        }

        const WifiControllerStatus current = Status();
        if (current.network.online) {
            PublishStatus("ONLINE");
        } else {
            PublishStatus("ASSOCIATING");
        }
    }

    RestartChildren();
    PublishStatus("DISABLED");
}

int NetConnectTcp(const char* host, uint16_t port) {
    struct addrinfo hints = {};
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%u", port);

    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = nullptr;
    int rc = getaddrinfo(host, portstr, &hints, &res);
    if (rc != 0 || !res) {
        ZI_LOGE(TAG, "解析 %s:%u 失败：%s", host, port,
                rc ? gai_strerror(rc) : "无结果");
        return -1;
    }

    int fd = -1;
    for (struct addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;

        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            break;
        }
        ::close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        ZI_LOGE(TAG, "连接 %s:%u 失败", host, port);
        return -1;
    }

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    ZI_LOGI(TAG, "TCP 已连接 %s:%u fd=%d", host, port, fd);
    return fd;
}

void NetClose(int fd) {
    if (fd >= 0) ::close(fd);
}

int MeasureTcpLatency(const std::string& url, int timeout_ms) {
    std::string host;
    uint16_t port = 0;
    if (timeout_ms <= 0 || !ParseTcpEndpoint(url, &host, &port)) return -1;

    struct addrinfo hints = {};
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%u", port);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), portstr, &hints, &res) != 0 || !res) return -1;

    int latency_ms = -1;
    for (struct addrinfo* ai = res; ai != nullptr && latency_ms < 0; ai = ai->ai_next) {
        const int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;

        const int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
            ::close(fd);
            continue;
        }

        const auto started = std::chrono::steady_clock::now();
        int result = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (result != 0 && errno == EINPROGRESS) {
            struct pollfd descriptor = {};
            descriptor.fd = fd;
            descriptor.events = POLLOUT;
            result = poll(&descriptor, 1, timeout_ms);
            if (result > 0 && (descriptor.revents & (POLLOUT | POLLERR | POLLHUP))) {
                int socket_error = 0;
                socklen_t error_size = sizeof(socket_error);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &error_size) == 0) {
                    result = socket_error;
                } else {
                    result = -1;
                }
            } else {
                result = -1;
            }
        }

        if (result == 0) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started);
            latency_ms = std::max(1, static_cast<int>(elapsed.count()));
        }
        ::close(fd);
    }
    freeaddrinfo(res);
    return latency_ms;
}

bool NetIsUp() {
    struct ifaddrs* ifa = nullptr;
    bool up = false;
    if (getifaddrs(&ifa) != 0) {
        return false;
    }
    for (struct ifaddrs* it = ifa; it != nullptr; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
        if (strcmp(it->ifa_name, "lo") == 0) continue;
        if (!(it->ifa_flags & IFF_UP)) continue;
        up = true;
        break;
    }
    freeifaddrs(ifa);
    return up;
}

NetworkStatus GetNetworkStatus() {
    NetworkStatus status;
    struct ifaddrs* ifa = nullptr;
    if (getifaddrs(&ifa) != 0) return status;
    const std::string wireless_interface = FindWirelessInterface();
    for (struct ifaddrs* it = ifa; it != nullptr; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
        if (strcmp(it->ifa_name, "lo") == 0 || !(it->ifa_flags & IFF_UP)) continue;
        if (!wireless_interface.empty() && wireless_interface != it->ifa_name) continue;
        char address[INET_ADDRSTRLEN] = {};
        const auto* sin = reinterpret_cast<const struct sockaddr_in*>(it->ifa_addr);
        if (!inet_ntop(AF_INET, &sin->sin_addr, address, sizeof(address))) continue;
        status.online = true;
        status.interface_name = it->ifa_name;
        status.ip_address = address;
        break;
    }
    if (!status.online) {
        for (struct ifaddrs* it = ifa; it != nullptr; it = it->ifa_next) {
            if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
            if (strcmp(it->ifa_name, "lo") == 0 || !(it->ifa_flags & IFF_UP)) continue;
            char address[INET_ADDRSTRLEN] = {};
            const auto* sin = reinterpret_cast<const struct sockaddr_in*>(it->ifa_addr);
            if (!inet_ntop(AF_INET, &sin->sin_addr, address, sizeof(address))) continue;
            status.online = true;
            status.interface_name = it->ifa_name;
            status.ip_address = address;
            break;
        }
    }
    freeifaddrs(ifa);
    if (status.online && status.ssid.empty()) status.ssid = WpaCliSsid(status.interface_name);
    std::ifstream wireless("/proc/net/wireless");
    std::string line;
    while (std::getline(wireless, line)) {
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string iface = Trim(line.substr(0, colon));
        if (iface != status.interface_name) continue;
        std::istringstream values(line.substr(colon + 1));
        std::string status_flags;
        double link = 0;
        if (values >> status_flags >> link)
            status.signal_percent = std::max(0, std::min(100, static_cast<int>(link * 100 / 70)));
        break;
    }
    return status;
}

}  // namespace hal
}  // namespace zhi
