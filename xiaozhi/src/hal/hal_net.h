#ifndef ZHI_EYE_HAL_NET_H
#define ZHI_EYE_HAL_NET_H

#include <cstdint>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <thread>
#include <vector>

namespace zhi {
namespace hal {

// 网络抽象：提供 BSD socket 封装，以及 RV1106 上由应用维护的 Wi-Fi 控制器。
// 返回的 socket fd 是普通文件描述符，可直接用于 read/write。

// 解析主机名并建立 TCP 连接（阻塞）。成功返回 fd（>=0），失败返回 <0。
// 超时由 OS 控制；连接建立后自动设置 TCP_NODELAY。
int NetConnectTcp(const char* host, uint16_t port);

// 关闭一个由 NetConnectTcp() 打开的 fd。
void NetClose(int fd);

// 测量 WebSocket/HTTP 地址的 TCP 建连耗时（毫秒）。失败或地址不支持时返回 -1。
// 只做 TCP connect，不进行 TLS 或 WebSocket 握手，调用可安全放在后台线程。
int MeasureTcpLatency(const std::string& url, int timeout_ms = 1500);

// 网络链路是否已就绪（Luckfox 上表示存在默认路由且可以 ping 通网关）。
// 默认实现：检查 getifaddrs 是否存在已启用、非回环且有地址的接口。
bool NetIsUp();

struct NetworkStatus {
    bool online = false;
    std::string interface_name;
    std::string ip_address;
    std::string ssid;
    int signal_percent = -1;
};

struct WifiNetwork {
    std::string ssid;
    int signal_percent = -1;
    bool secure = false;
};

struct WifiControllerConfig {
    bool enabled = true;
    std::string interface_name = "wlan0";
    std::string wpa_supplicant = "wpa_supplicant";
    std::string wpa_cli = "wpa_cli";
    std::string udhcpc = "udhcpc";
    std::string ip = "ip";
    std::string ifconfig = "ifconfig";
    std::string config_path = "/data/wpa_supplicant.conf";
    std::string ctrl_dir = "/var/run/wpa_supplicant";
    int status_interval_ms = 1000;
    int connect_timeout_ms = 20000;
};

struct WifiControllerStatus {
    bool enabled = true;
    std::string phase = "STARTING";
    NetworkStatus network;
    std::string error;
};

// 管理 RV1106 的 Wi-Fi 用户态链路。优先复用 Buildroot 已启动的 wpa_supplicant
// 控制接口；控制器线程只停止和清理由自己创建的 wpa_supplicant/udhcpc 链路。
class WifiController {
public:
    using StatusCallback = std::function<void(const WifiControllerStatus&)>;

    explicit WifiController(const WifiControllerConfig& config = {},
                            StatusCallback callback = {});
    ~WifiController();

    WifiController(const WifiController&) = delete;
    WifiController& operator=(const WifiController&) = delete;

    // 启动/停止均为生命周期操作；网络未准备好时 Start() 仍立即返回。
    bool Start();
    void Stop();

    // 只改变控制器的期望状态，实际进程操作在控制器线程完成。
    void SetEnabled(bool enabled);
    bool IsEnabled() const;

    // 读取扫描结果或切换配置。两者可以阻塞，但不会阻塞控制器线程或 LVGL 线程。
    bool Scan(std::vector<WifiNetwork>* networks, std::string* error = nullptr);
    bool Connect(const std::string& ssid, const std::string& password,
                 std::string* error = nullptr);

    WifiControllerStatus Status() const;

private:
    void Run();
    void RunLoop();
    void PublishStatus(const char* phase, const std::string& error = {});
    void StopChildren();
    bool RestartChildren();
    void ResetInterface();
    bool EnsureConfigFile(std::string* error);
    bool WriteNetworkConfig(const std::string& ssid, const std::string& password,
                            std::string* error);
    bool ApplyExternalNetwork(const std::string& ssid, const std::string& password,
                              std::string* error);
    bool WaitForControl(int timeout_ms, std::string* error);
    bool WaitUntilOnline(int timeout_ms, const std::string& expected_ssid,
                         std::string* error);

    WifiControllerConfig config_;
    StatusCallback callback_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::mutex command_mutex_;
    std::thread thread_;
    bool started_ = false;
    bool stop_requested_ = false;
    bool enabled_ = true;
    bool restart_requested_ = false;
    bool external_wpa_ = false;
    bool owns_link_ = false;
    pid_t wpa_pid_ = -1;
    pid_t udhcpc_pid_ = -1;
    WifiControllerStatus status_;
};

// 读取当前非回环 IPv4 接口。SSID 和信号取决于系统网络管理器，未知时留空或为 -1。
NetworkStatus GetNetworkStatus();

}  // namespace hal
}  // namespace zhi

#endif  // ZHI_EYE_HAL_NET_H
