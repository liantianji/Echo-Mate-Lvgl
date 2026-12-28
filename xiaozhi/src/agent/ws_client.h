#ifndef ZHI_EYE_AGENT_WS_CLIENT_H
#define ZHI_EYE_AGENT_WS_CLIENT_H

#include <cstddef>
#include <cstdint>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace zhi {
namespace agent {

// 传输层抽象：底层既可用纯 TCP，也可用 mbedTLS。
class Transport {
public:
    virtual ~Transport() = default;
    virtual bool Connect(const std::string& host, uint16_t port, int timeout_ms) = 0;
    virtual int  Read(uint8_t* buf, size_t len) = 0;
    virtual int  Write(const uint8_t* buf, size_t len) = 0;
    // 仅对下一次有界操作（HTTP 升级握手）生效。设置为 0 后恢复正常的
    // 无限阻塞会话读取行为。
    virtual void SetReadTimeout(int timeout_ms) = 0;
    // 立即唤醒正在阻塞的 Read/Write，不释放对象内存。
    virtual void Interrupt() = 0;
    virtual void Close() = 0;
};

// 极简 WebSocket（RFC 6455）客户端。
class WsClient {
public:
    using MessageCallback = std::function<void(const uint8_t* data, size_t len, bool binary)>;
    using CloseCallback   = std::function<void(int code, const std::string& reason)>;

    WsClient();
    ~WsClient();

    // 连接 wss:// 或 ws:// 服务器并完成握手。阻塞，默认超时 10 秒。
    bool Connect(const std::string& url, int timeout_ms = 10000);

    void SetHeader(const std::string& name, const std::string& value);
    void ClearHeaders() { headers_.clear(); }
    void SetMessageCallback(MessageCallback cb) { on_message_ = std::move(cb); }
    void SetCloseCallback(CloseCallback cb) { on_close_ = std::move(cb); }

    bool IsConnected() const { return connected_; }
    int  GetLastError() const { return last_error_; }

    // 发送文本（WS text frame）和二进制（WS binary frame）。返回 true 表示已发送。
    bool Send(const std::string& text);
    bool SendBinary(const uint8_t* data, size_t len);

    // 限制下一次接收操作的等待时间。设置为 0 后恢复正常的无限阻塞会话读取，
    // 用于限制服务器 hello 的截止时间，同时不让其他闲置会话超时。
    void SetReadTimeout(int timeout_ms);

    // 消息接收循环: 阻塞直到断开。返回断开码。
    int Run();

    // 关闭并回收连接。
    void Close();
    void SendClose(int code = 1000, const std::string& reason = "");

private:
    bool ConnectUrlParse(const std::string& url, bool* use_tls, std::string* host, uint16_t* port,
                         std::string* path);
    bool PerformHandshake(const std::string& host, const std::string& path);
    bool WriteAll(const uint8_t* data, size_t len);
    int  ReadExact(uint8_t* buf, size_t len);
    bool SendFrame(uint8_t opcode, const uint8_t* payload, size_t len);

    std::shared_ptr<Transport> tx_;
    mutable std::mutex tx_mutex_;
    mutable std::mutex write_mutex_;

    std::vector<std::pair<std::string, std::string>> headers_;
    // 预读缓冲区：解析 HTTP 升级时，即使调用方只需要一个字节，TLS 也经常会
    // 返回完整的应用数据记录。
    mutable std::mutex rx_mutex_;
    std::vector<uint8_t> rx_buffer_;
    size_t rx_offset_ = 0;
    MessageCallback on_message_;
    CloseCallback on_close_;
    std::atomic<bool> connected_{false};
    int last_error_ = 0;
    std::atomic<bool> run_started_{false};
    std::atomic<bool> close_requested_{false};
};

}  // namespace agent
}  // namespace zhi

#endif  // ZHI_EYE_AGENT_WS_CLIENT_H
