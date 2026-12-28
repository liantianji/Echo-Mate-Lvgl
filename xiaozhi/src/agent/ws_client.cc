#include "agent/ws_client.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdlib>

#include "hal/hal_log.h"
#include "net/ca_bundle.h"

// --- TLS：mbedtls ---
#include <mbedtls/base64.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/sha1.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#define TAG "ws"

namespace zhi {
namespace agent {

namespace {

}  // namespace

namespace {

constexpr int kDefaultIoTimeoutMs = 10000;
constexpr size_t kMaxWsPayload = 64 * 1024;

bool WaitFd(int fd, short events, int timeout_ms) {
    struct pollfd pfd = {fd, events, 0};
    int rc;
    do {
        rc = poll(&pfd, 1, timeout_ms);
    } while (rc < 0 && errno == EINTR);
    return rc > 0 && (pfd.revents & (events | POLLERR | POLLHUP));
}

bool ParsePort(const std::string& text, uint16_t* port) {
    if (text.empty()) return false;
    char* end = nullptr;
    long value = strtol(text.c_str(), &end, 10);
    if (!end || *end != '\0' || value <= 0 || value > 65535) return false;
    *port = (uint16_t)value;
    return true;
}

bool ConnectSocket(int fd, const struct sockaddr* addr, socklen_t addrlen, int timeout_ms) {
    if (timeout_ms <= 0) return connect(fd, addr, addrlen) == 0;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return false;
    int rc = connect(fd, addr, addrlen);
    if (rc < 0 && errno == EINPROGRESS) {
        if (!WaitFd(fd, POLLOUT, timeout_ms)) rc = -1;
        else {
            int error = 0;
            socklen_t len = sizeof(error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0 || error != 0) {
                errno = error ? error : errno;
                rc = -1;
            } else {
                rc = 0;
            }
        }
    }
    fcntl(fd, F_SETFL, flags);
    return rc == 0;
}

void SetSocketTimeout(int fd, int timeout_ms) {
    if (timeout_ms <= 0) return;
    struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    // Run() 必须允许服务器无限期闲置。只限制写入时间，Close() 则使用
    // shutdown() 唤醒阻塞中的读取。
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

bool HeaderHasToken(const std::string& response, const char* header, const char* expected) {
    std::string lower = response;
    for (char& ch : lower) ch = (char)tolower((unsigned char)ch);
    const std::string prefix = std::string(header) + ":";
    const std::string token = expected;
    size_t pos = 0;
    while ((pos = lower.find(prefix, pos)) != std::string::npos) {
        if (pos != 0 && lower[pos - 1] != '\n') {
            pos += prefix.size();
            continue;
        }
        size_t end = lower.find('\n', pos + prefix.size());
        if (end == std::string::npos) end = lower.size();
        size_t value = pos + prefix.size();
        while (value < end) {
            while (value < end && (lower[value] == ' ' || lower[value] == '\t' ||
                                   lower[value] == ',')) ++value;
            size_t token_end = value;
            while (token_end < end && lower[token_end] != ',' && lower[token_end] != ' ' &&
                   lower[token_end] != '\t' && lower[token_end] != '\r') ++token_end;
            if (lower.substr(value, token_end - value) == token) return true;
            value = token_end + 1;
        }
        pos = end;
    }
    return false;
}

bool FillRandom(uint8_t* data, size_t len) {
    static int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::read(fd, data + off, len - off);
        if (n > 0) off += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else break;
    }
    return off == len;
}

// ---------------- 传输层 ----------------
class FdTransport final : public Transport {
public:
    FdTransport() : fd_(-1) {}
    ~FdTransport() override { Close(); }

    bool Connect(const std::string& host, uint16_t port, int timeout_ms) override {
        struct addrinfo hints = {};
        char portstr[16];
        snprintf(portstr, sizeof(portstr), "%u", port);
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;

        struct addrinfo* res = nullptr;
        if (getaddrinfo(host.c_str(), portstr, &hints, &res) != 0 || !res) return false;
        fd_ = -1;
        for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
            int s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (s < 0) continue;
            if (ConnectSocket(s, ai->ai_addr, ai->ai_addrlen, timeout_ms)) {
                fd_ = s;
                break;
            }
            ::close(s);
        }
        freeaddrinfo(res);
        if (fd_ < 0) return false;
        int one = 1;
        setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        SetSocketTimeout(fd_, timeout_ms);
        return true;
    }

    int Read(uint8_t* buf, size_t len) override {
        if (read_timeout_ms_ > 0 && !WaitFd(fd_, POLLIN, read_timeout_ms_)) return -1;
        return ::recv(fd_, buf, len, 0);
    }
    int Write(const uint8_t* buf, size_t len) override {
        int rc = ::send(fd_, buf, len, MSG_NOSIGNAL);
        if (rc < 0) ZI_LOGE(TAG, "套接字写入失败：fd=%d errno=%d", fd_, errno);
        return rc;
    }
    void Interrupt() override {
        if (fd_ >= 0) ::shutdown(fd_, SHUT_RDWR);
    }
    void SetReadTimeout(int timeout_ms) override { read_timeout_ms_ = timeout_ms; }
    void Close() override {
        if (fd_ >= 0) { ::shutdown(fd_, SHUT_RDWR); ::close(fd_); fd_ = -1; }
    }

    int fd_ = -1;
    int read_timeout_ms_ = 0;
};

class TlsTransport final : public Transport {
public:
    TlsTransport() {
        mbedtls_entropy_init(&entropy_);
        mbedtls_ctr_drbg_init(&drbg_);
        mbedtls_ssl_init(&ssl_);
        mbedtls_ssl_config_init(&conf_);
        mbedtls_x509_crt_init(&ca_);
    }
    ~TlsTransport() override { Close(); }

    bool Connect(const std::string& host, uint16_t port, int timeout_ms) override {
        FdTransport tcp;
        if (!tcp.Connect(host, port, timeout_ms)) {
            ZI_LOGE(TAG, "TLS：TCP 连接失败 %s:%u", host.c_str(), port);
            return false;
        }
        host_ = host;
        fd_ = tcp.fd_;
        tcp.fd_ = -1;  // 转移所有权
        int flags = fcntl(fd_, F_GETFL, 0);
        if (flags < 0 || fcntl(fd_, F_SETFL, flags | O_NONBLOCK) < 0) return false;

        timeout_ms_ = timeout_ms;
        if (mbedtls_ctr_drbg_seed(&drbg_, mbedtls_entropy_func, &entropy_, nullptr, 0) != 0) {
            ZI_LOGE(TAG, "TLS：随机数发生器初始化失败"); return false;
        }
        if (mbedtls_ssl_config_defaults(&conf_, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                        MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
            return false;
        }
        mbedtls_ssl_conf_min_version(&conf_, MBEDTLS_SSL_MAJOR_VERSION_3,
                                     MBEDTLS_SSL_MINOR_VERSION_3);
        if (!zhi::net::ParseEmbeddedCaBundle(&ca_)) {
            ZI_LOGE(TAG, "TLS：内置 CA 证书包不可用");
            return false;
        }
        mbedtls_ssl_conf_ca_chain(&conf_, &ca_, nullptr);
        mbedtls_ssl_conf_authmode(&conf_, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_rng(&conf_, mbedtls_ctr_drbg_random, &drbg_);

        if (mbedtls_ssl_setup(&ssl_, &conf_) != 0) {
            ZI_LOGE(TAG, "TLS：上下文配置失败");
            return false;
        }
        if (mbedtls_ssl_set_hostname(&ssl_, host.c_str()) != 0) { return false; }

        mbedtls_ssl_set_bio(&ssl_, &fd_, mbedtls_net_send, mbedtls_net_recv, nullptr);

        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms_ > 0 ? timeout_ms_ : kDefaultIoTimeoutMs);
        int rc;
        while ((rc = mbedtls_ssl_handshake(&ssl_)) != 0) {
            if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) {
                ZI_LOGE(TAG, "TLS：握手失败 -0x%04x", (unsigned)-rc);
                return false;
            }
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0 || !WaitFd(fd_, POLLIN | POLLOUT, (int)left)) return false;
        }
        handshake_done_ = true;
        ZI_LOGI(TAG, "TLS 握手成功（%s）", host.c_str());
        return true;
    }

    int Read(uint8_t* buf, size_t len) override {
        short events = POLLIN;
        const bool bounded = read_timeout_ms_ > 0;
        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(read_timeout_ms_);
        for (;;) {
            int wait_ms = 1000;
            if (bounded) {
                auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now()).count();
                if (left <= 0) {
                    ZI_LOGW(TAG, "TLS 读取超时：fd=%d 请求=%zu 字节", fd_, len);
                    return MBEDTLS_ERR_SSL_TIMEOUT;
                }
                wait_ms = (int)std::min<int64_t>(left, 1000);
            }
            if (!WaitFd(fd_, events, wait_ms)) continue;
            std::lock_guard<std::mutex> lock(ssl_mutex_);
            int rc = mbedtls_ssl_read(&ssl_, buf, len);
            if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) {
                if (rc <= 0) {
                    ZI_LOGW(TAG, "TLS 读取返回码=%d（0x%04x）fd=%d 请求=%zu 字节", rc,
                            (unsigned)(rc < 0 ? -rc : rc), fd_, len);
                }
                return rc;
            }
            events = rc == MBEDTLS_ERR_SSL_WANT_WRITE ? POLLOUT : POLLIN;
        }
    }
    void Interrupt() override {
        if (fd_ >= 0) ::shutdown(fd_, SHUT_RDWR);
    }
    void SetReadTimeout(int timeout_ms) override { read_timeout_ms_ = timeout_ms; }
    int Write(const uint8_t* buf, size_t len) override {
        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms_ > 0 ? timeout_ms_ : kDefaultIoTimeoutMs);
        for (;;) {
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0 || !WaitFd(fd_, POLLIN | POLLOUT, (int)left)) return -1;
            std::lock_guard<std::mutex> lock(ssl_mutex_);
            int rc = mbedtls_ssl_write(&ssl_, buf, len);
            if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) return rc;
        }
    }
    void Close() override {
        if (!initialized_) return;
        if (fd_ >= 0) {
            if (handshake_done_) mbedtls_ssl_close_notify(&ssl_);
            ::close(fd_);
            fd_ = -1;
        }
        mbedtls_x509_crt_free(&ca_);
        mbedtls_ssl_free(&ssl_);
        mbedtls_ssl_config_free(&conf_);
        mbedtls_ctr_drbg_free(&drbg_);
        mbedtls_entropy_free(&entropy_);
        initialized_ = false;
    }

    int fd_ = -1;
    int timeout_ms_ = kDefaultIoTimeoutMs;
    int read_timeout_ms_ = 0;
    bool initialized_ = true;
    bool handshake_done_ = false;
    std::mutex ssl_mutex_;
    std::string host_;
    mbedtls_entropy_context entropy_;
    mbedtls_ctr_drbg_context drbg_;
    mbedtls_ssl_config conf_;
    mbedtls_ssl_context ssl_;
    mbedtls_x509_crt ca_;
};

}  // namespace

// ================= WsClient =================
WsClient::WsClient() = default;
WsClient::~WsClient() { Close(); }

bool WsClient::ConnectUrlParse(const std::string& url, bool* use_tls, std::string* host,
                               uint16_t* port, std::string* path) {
    std::string rest;
    if (url.rfind("wss://", 0) == 0) { *use_tls = true; rest = url.substr(6); }
    else if (url.rfind("ws://", 0) == 0) { *use_tls = false; rest = url.substr(5); }
    else return false;

    size_t slash = rest.find('/');
    std::string authority = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    *path = (slash == std::string::npos) ? "/" : rest.substr(slash);

    size_t colon = authority.rfind(':');
    size_t closing_bracket = authority.find(']');
    if (closing_bracket != std::string::npos) {
        if (!authority.empty() && authority[0] == '[' && closing_bracket > 1) {
            *host = authority.substr(1, closing_bracket - 1);
        } else {
            return false;
        }
        if (closing_bracket + 1 < authority.size()) {
            if (authority[closing_bracket + 1] != ':' ||
                !ParsePort(authority.substr(closing_bracket + 2), port)) return false;
        } else {
            *port = *use_tls ? 443 : 80;
        }
    } else if (colon != std::string::npos) {
        if (authority.find(':') != colon) return false;  // IPv6 地址必须使用方括号。
        *host = authority.substr(0, colon);
        if (!ParsePort(authority.substr(colon + 1), port)) return false;
    } else {
        *host = authority;
        *port = *use_tls ? 443 : 80;
    }
    if (path->empty()) *path = "/";
    return !host->empty() && host->find('\r') == std::string::npos &&
           host->find('\n') == std::string::npos && path->find('\r') == std::string::npos &&
           path->find('\n') == std::string::npos;
}

void WsClient::SetHeader(const std::string& name, const std::string& value) {
    for (auto& h : headers_) {
        if (h.first == name) {
            h.second = value;
            return;
        }
    }
    headers_.push_back({name, value});
}

bool WsClient::Connect(const std::string& url, int timeout_ms) {
    if (run_started_) {
        last_error_ = 5;
        return false;
    }
    Close();
    close_requested_ = false;
    {
        std::lock_guard<std::mutex> rx_lock(rx_mutex_);
        rx_buffer_.clear();
        rx_offset_ = 0;
    }

    bool use_tls; std::string host, path; uint16_t port;
    if (!ConnectUrlParse(url, &use_tls, &host, &port, &path)) {
        ZI_LOGE(TAG, "无效地址：%s", url.c_str());
        last_error_ = 1; return false;
    }

    {
        std::lock_guard<std::mutex> lock(tx_mutex_);
        if (use_tls) tx_ = std::make_shared<TlsTransport>();
        else tx_ = std::make_shared<FdTransport>();
    }

    std::shared_ptr<Transport> tx;
    {
        std::lock_guard<std::mutex> lock(tx_mutex_);
        tx = tx_;
    }
    if (!tx->Connect(host, port, timeout_ms)) {
        ZI_LOGE(TAG, "连接失败 %s:%u", host.c_str(), port);
        last_error_ = 2;
        std::lock_guard<std::mutex> lock(tx_mutex_);
        tx_.reset();
        return false;
    }
    if (!PerformHandshake(host, path)) {
        ZI_LOGE(TAG, "WebSocket 握手失败 %s", url.c_str());
        last_error_ = 3;
        std::lock_guard<std::mutex> lock(tx_mutex_);
        tx_.reset();
        return false;
    }
    connected_ = true;
    last_error_ = 0;
    ZI_LOGI(TAG, "WebSocket 已连接：%s", url.c_str());
    return true;
}

bool WsClient::WriteAll(const uint8_t* data, size_t len) {
    std::shared_ptr<Transport> tx;
    {
        std::lock_guard<std::mutex> lock(tx_mutex_);
        tx = tx_;
    }
    if (!tx) return false;
    size_t off = 0;
    while (off < len) {
        int n = tx->Write(data + off, len - off);
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}

int WsClient::ReadExact(uint8_t* buf, size_t len) {
    std::shared_ptr<Transport> tx;
    {
        std::lock_guard<std::mutex> lock(tx_mutex_);
        tx = tx_;
    }
    if (!tx) return -1;
    size_t off = 0;
    while (off < len) {
        {
            std::lock_guard<std::mutex> rx_lock(rx_mutex_);
            if (rx_offset_ < rx_buffer_.size()) {
                size_t available = rx_buffer_.size() - rx_offset_;
                size_t take = std::min(available, len - off);
                memcpy(buf + off, rx_buffer_.data() + rx_offset_, take);
                rx_offset_ += take;
                off += take;
                if (rx_offset_ == rx_buffer_.size()) {
                    rx_buffer_.clear();
                    rx_offset_ = 0;
                }
                continue;
            }
        }

        // 读取完整 TLS 记录（或传输层当前能提供的全部数据），再只消费本次调用
        // 所需的部分。这样解析 HTTP 时不必反复使用单字节目标缓冲区调用 mbedTLS。
        uint8_t chunk[4096];
        int n = tx->Read(chunk, sizeof(chunk));
        if (n <= 0) {
            ZI_LOGW(TAG, "精确读取失败：返回=%d 偏移=%zu/%zu", n, off, len);
            return n;
        }
        size_t take = std::min((size_t)n, len - off);
        memcpy(buf + off, chunk, take);
        off += take;
        if ((size_t)n > take) {
            std::lock_guard<std::mutex> rx_lock(rx_mutex_);
            rx_buffer_.assign(chunk + take, chunk + n);
            rx_offset_ = 0;
        }
    }
    return (int)len;
}

bool WsClient::PerformHandshake(const std::string& host, const std::string& path) {
    std::shared_ptr<Transport> tx;
    {
        std::lock_guard<std::mutex> lock(tx_mutex_);
        tx = tx_;
    }
    if (!tx) return false;
    tx->SetReadTimeout(kDefaultIoTimeoutMs);

    // Sec-WebSocket-Key: 16 字节系统熵 -> base64
    char key[25];
    {
        uint8_t buf[16];
        if (!FillRandom(buf, sizeof(buf))) {
            ZI_LOGE(TAG, "无法读取 /dev/urandom");
            return false;
        }
        size_t olen = 0;
        if (mbedtls_base64_encode((unsigned char*)key, sizeof(key), &olen, buf, 16) != 0) {
            return false;
        }
        key[olen] = '\0';
    }

    std::string req = "GET " + path + " HTTP/1.1\r\n";
    req += "Host: " + host + "\r\n";
    req += "Upgrade: websocket\r\n";
    req += "Connection: Upgrade\r\n";
    req += "Sec-WebSocket-Key: " + std::string(key) + "\r\n";
    req += "Sec-WebSocket-Version: 13\r\n";
    for (const auto& h : headers_) {
        if (h.first.empty()) continue;
        req += h.first + ": " + h.second + "\r\n";
    }
    req += "\r\n";

    ZI_LOGD(TAG, "WebSocket 握手请求：%s", req.c_str());
    if (!WriteAll((const uint8_t*)req.data(), req.size())) return false;
    ZI_LOGD(TAG, "WebSocket 握手请求已发送，字节数=%zu", req.size());

    // 读取 HTTP 响应头(直到 \r\n\r\n)
    std::string resp;
    char c;
    while (resp.find("\r\n\r\n") == std::string::npos) {
        if (ReadExact((uint8_t*)&c, 1) != 1) return false;
        resp += c;
        if ((resp.size() & 31u) == 0) {
            ZI_LOGD(TAG, "WebSocket 握手响应字节数=%zu", resp.size());
        }
        if (resp.size() > 8192) return false;
    }
    ZI_LOGD(TAG, "WebSocket 握手响应：%s", resp.c_str());
    if (resp.rfind("HTTP/1.1 101", 0) != 0 && resp.rfind("HTTP/1.0 101", 0) != 0) {
        ZI_LOGE(TAG, "握手响应无效：%s", resp.c_str());
        return false;
    }
    if (!HeaderHasToken(resp, "upgrade", "websocket") ||
        !HeaderHasToken(resp, "connection", "upgrade")) {
        ZI_LOGE(TAG, "WebSocket 升级头无效");
        return false;
    }

    uint8_t digest[20];
    const std::string magic = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    const std::string accept_input = std::string(key) + magic;
    if (mbedtls_sha1_ret((const unsigned char*)accept_input.data(), accept_input.size(), digest) != 0) {
        return false;
    }
    char expected_buf[32];
    size_t expected_len = 0;
    if (mbedtls_base64_encode((unsigned char*)expected_buf, sizeof(expected_buf), &expected_len, digest,
                              sizeof(digest)) != 0) {
        return false;
    }
    std::string expected(expected_buf, expected_len);
    std::string lower = resp;
    for (char& ch : lower) ch = (char)tolower((unsigned char)ch);
    size_t pos = lower.find("sec-websocket-accept:");
    if (pos == std::string::npos) return false;
    pos += strlen("sec-websocket-accept:");
    while (pos < resp.size() && (resp[pos] == ' ' || resp[pos] == '\t')) ++pos;
    size_t end = resp.find('\r', pos);
    if (end == std::string::npos) end = resp.find('\n', pos);
    if (end == std::string::npos) end = resp.size();
    while (end > pos && (resp[end - 1] == ' ' || resp[end - 1] == '\t')) --end;
    if (resp.substr(pos, end - pos) != expected) {
        ZI_LOGE(TAG, "WebSocket Accept 校验不匹配");
        return false;
    }
    tx->SetReadTimeout(0);
    ZI_LOGI(TAG, "WebSocket 握手成功（101）");
    return true;
}

bool WsClient::SendFrame(uint8_t opcode, const uint8_t* payload, size_t len) {
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (!connected_) return false;
    if (len > kMaxWsPayload) return false;
    uint8_t hdr[14];
    size_t n = 0;
    hdr[n++] = 0x80 | opcode;  // FIN=1
    if (len < 126) {
        hdr[n++] = 0x80 | (uint8_t)len;  // MASK=1
    } else if (len <= 0xFFFF) {
        hdr[n++] = 0x80 | 126;
        hdr[n++] = (uint8_t)(len >> 8);
        hdr[n++] = (uint8_t)(len & 0xFF);
    } else {
        hdr[n++] = 0x80 | 127;
        uint64_t l = len;
        for (int i = 7; i >= 0; --i) hdr[n++] = (uint8_t)(l >> (i * 8));
    }
    uint8_t mask[4];
    if (!FillRandom(mask, sizeof(mask))) return false;
    memcpy(hdr + n, mask, 4); n += 4;

    // TCP/TLS 可分多次 write 发送同一个 WS 帧。分块掩码避免每个 60ms 音频帧
    // 都分配一块 header+payload 临时 vector。
    if (!WriteAll(hdr, n)) return false;
    uint8_t masked[2048];
    size_t offset = 0;
    while (offset < len) {
        size_t chunk = std::min(sizeof(masked), len - offset);
        for (size_t i = 0; i < chunk; ++i) {
            masked[i] = payload[offset + i] ^ mask[(offset + i) % 4];
        }
        if (!WriteAll(masked, chunk)) return false;
        offset += chunk;
    }
    return true;
}

bool WsClient::Send(const std::string& text) {
    if (!connected_) return false;
    return SendFrame(0x1, (const uint8_t*)text.data(), text.size());
}

bool WsClient::SendBinary(const uint8_t* data, size_t len) {
    if (!connected_) return false;
    return SendFrame(0x2, data, len);
}

void WsClient::SetReadTimeout(int timeout_ms) {
    std::shared_ptr<Transport> tx;
    {
        std::lock_guard<std::mutex> lock(tx_mutex_);
        tx = tx_;
    }
    if (tx) tx->SetReadTimeout(timeout_ms);
}

void WsClient::SendClose(int code, const std::string& reason) {
    std::vector<uint8_t> payload;
    payload.push_back((uint8_t)(code >> 8));
    payload.push_back((uint8_t)(code & 0xFF));
    payload.insert(payload.end(), reason.begin(), reason.end());
    SendFrame(0x8, payload.data(), payload.size());
}

int WsClient::Run() {
    bool expected = false;
    if (!run_started_.compare_exchange_strong(expected, true)) return 0;

    std::vector<uint8_t> buf;
    bool close_notified = false;
    int close_code = 1006;
    while (connected_) {
        // 当前设备协议只发送完整单帧；拒绝分片和保留位，避免无界拼包。
        uint8_t b[2];
        if (ReadExact(b, 2) != 2) break;
        ZI_LOGD(TAG, "收到 WebSocket 帧头：b0=0x%02x b1=0x%02x", b[0], b[1]);
        bool fin = (b[0] & 0x80) != 0;
        uint8_t rsv = b[0] & 0x70;
        uint8_t opcode = b[0] & 0x0F;
        bool masked = (b[1] & 0x80) != 0;
        uint64_t len = b[1] & 0x7F;
        bool valid_opcode = opcode == 0x1 || opcode == 0x2 || opcode == 0x8 ||
                            opcode == 0x9 || opcode == 0xA;
        if (!fin || rsv != 0 || masked || !valid_opcode) {
            ZI_LOGW(TAG, "WebSocket 帧无效：fin=%d rsv=0x%x opcode=0x%x masked=%d", fin ? 1 : 0,
                    rsv, opcode, masked ? 1 : 0);
            break;
        }

        if (len == 126) {
            uint8_t e[2]; if (ReadExact(e, 2) != 2) break;
            len = ((uint64_t)e[0] << 8) | e[1];
        } else if (len == 127) {
            uint8_t e[8]; if (ReadExact(e, 8) != 8) break;
            len = 0; for (int i = 0; i < 8; ++i) len = (len << 8) | e[i];
        }
        if (opcode >= 0x8 && len > 125) break;
        if (len > kMaxWsPayload) break;

        buf.resize((size_t)len);
        if (len > 0 && ReadExact(buf.data(), (size_t)len) != (int)len) break;

        switch (opcode) {
            case 0x1:
                if (on_message_) on_message_(buf.data(), buf.size(), false);
                break;
            case 0x2:
                if (on_message_) on_message_(buf.data(), buf.size(), true);
                break;
            case 0x8: {
                close_code = 1005;
                if (len >= 2) close_code = ((int)buf[0] << 8) | buf[1];
                std::string reason((const char*)buf.data() + (len >= 2 ? 2 : 0),
                                   len >= 2 ? len - 2 : 0);
                SendClose(close_code, "");
                connected_ = false;
                close_notified = true;
                if (on_close_) on_close_(close_code, reason);
                break;
            }
            case 0x9:
                SendFrame(0xA, buf.data(), buf.size());
                break;
            case 0xA:
                break;
            default:
                break;
        }
    }

    connected_ = false;
    if (!close_notified && !close_requested_ && on_close_) on_close_(1006, "传输连接已关闭");
    run_started_ = false;
    return close_notified ? close_code : close_requested_ ? 1000 : 1006;
}

void WsClient::Close() {
    close_requested_ = true;
    connected_ = false;
    std::shared_ptr<Transport> tx;
    {
        std::lock_guard<std::mutex> tx_lock(tx_mutex_);
        tx = tx_;
        tx_.reset();
    }
    if (tx) tx->Interrupt();
    {
        std::lock_guard<std::mutex> rx_lock(rx_mutex_);
        rx_buffer_.clear();
        rx_offset_ = 0;
    }
}

}  // namespace agent
}  // namespace zhi
