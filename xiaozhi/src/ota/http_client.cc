#include "ota/http_client.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "hal/hal_log.h"
#include "net/ca_bundle.h"

// --- TLS ---
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#define TAG "http"

namespace zhi {
namespace ota {

namespace {

constexpr int kHttpTimeoutMs = 10000;
constexpr size_t kMaxHttpLine = 8192;
constexpr size_t kMaxHttpBody = 2 * 1024 * 1024;

bool ParsePort(const std::string& text, uint16_t* port) {
    if (text.empty()) return false;
    char* end = nullptr;
    long value = strtol(text.c_str(), &end, 10);
    if (!end || *end != '\0' || value <= 0 || value > 65535) return false;
    *port = (uint16_t)value;
    return true;
}

std::string TrimWhitespace(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t')) ++begin;
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t')) --end;
    return text.substr(begin, end - begin);
}

bool ParseSize(const std::string& text, int base, size_t* value) {
    std::string trimmed = TrimWhitespace(text);
    if (trimmed.empty()) return false;
    char* end = nullptr;
    errno = 0;
    unsigned long parsed = strtoul(trimmed.c_str(), &end, base);
    if (errno == ERANGE || !end || *end != '\0' || parsed > SIZE_MAX) return false;
    *value = (size_t)parsed;
    return true;
}

bool HeaderHasToken(const std::string& value, const char* expected) {
    std::string lower = value;
    for (char& c : lower) c = (char)tolower((unsigned char)c);
    size_t pos = 0;
    while (pos < lower.size()) {
        while (pos < lower.size() && (lower[pos] == ' ' || lower[pos] == '\t' || lower[pos] == ',')) ++pos;
        size_t end = pos;
        while (end < lower.size() && lower[end] != ',' && lower[end] != ' ' && lower[end] != '\t') ++end;
        if (lower.substr(pos, end - pos) == expected) return true;
        pos = end + 1;
    }
    return false;
}

bool WaitFd(int fd, short events, int timeout_ms) {
    struct pollfd pfd = {fd, events, 0};
    int rc;
    do { rc = poll(&pfd, 1, timeout_ms); } while (rc < 0 && errno == EINTR);
    return rc > 0 && (pfd.revents & (events | POLLERR | POLLHUP));
}

bool ConnectSocket(int fd, const struct sockaddr* addr, socklen_t addrlen, int timeout_ms) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return false;
    int rc = connect(fd, addr, addrlen);
    if (rc < 0 && errno == EINPROGRESS) {
        if (!WaitFd(fd, POLLOUT, timeout_ms)) rc = -1;
        else {
            int error = 0;
            socklen_t len = sizeof(error);
            rc = getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) == 0 && error == 0 ? 0 : -1;
        }
    }
    fcntl(fd, F_SETFL, flags);
    return rc == 0;
}

void SetSocketTimeout(int fd) {
    struct timeval tv = {kHttpTimeoutMs / 1000, (kHttpTimeoutMs % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

class Transport {
public:
    virtual ~Transport() = default;
    virtual bool Connect(const std::string& host, uint16_t port, int timeout_ms) = 0;
    virtual int  Read(uint8_t* buf, size_t len) = 0;
    virtual int  Write(const uint8_t* buf, size_t len) = 0;
    virtual void Close() = 0;
};

class FdTransport final : public Transport {
public:
    ~FdTransport() override { Close(); }
    bool Connect(const std::string& host, uint16_t port, int timeout_ms) override {
        struct addrinfo hints = {};
        char p[16];
        snprintf(p, sizeof(p), "%u", port);
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* res = nullptr;
        if (getaddrinfo(host.c_str(), p, &hints, &res) != 0 || !res) return false;
        fd_ = -1;
        for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
            int s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (s < 0) continue;
            if (ConnectSocket(s, ai->ai_addr, ai->ai_addrlen, timeout_ms)) { fd_ = s; break; }
            ::close(s);
        }
        freeaddrinfo(res);
        if (fd_ < 0) return false;
        int one = 1;
        setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        SetSocketTimeout(fd_);
        return true;
    }
    int Read(uint8_t* buf, size_t len) override { return ::recv(fd_, buf, len, 0); }
    int Write(const uint8_t* buf, size_t len) override { return ::send(fd_, buf, len, MSG_NOSIGNAL); }
    void Close() override { if (fd_ >= 0) { ::close(fd_); fd_ = -1; } }
    int fd_ = -1;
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
        if (!tcp.Connect(host, port, timeout_ms)) return false;
        fd_ = tcp.fd_;
        tcp.fd_ = -1;

        timeout_ms_ = timeout_ms;
        SetSocketTimeout(fd_);
        if (mbedtls_ctr_drbg_seed(&drbg_, mbedtls_entropy_func, &entropy_, nullptr, 0) != 0) return false;
        if (mbedtls_ssl_config_defaults(&conf_, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                        MBEDTLS_SSL_PRESET_DEFAULT) != 0) return false;
        mbedtls_ssl_conf_min_version(&conf_, MBEDTLS_SSL_MAJOR_VERSION_3,
                                     MBEDTLS_SSL_MINOR_VERSION_3);
        if (!zhi::net::ParseEmbeddedCaBundle(&ca_)) return false;
        mbedtls_ssl_conf_ca_chain(&conf_, &ca_, nullptr);
        mbedtls_ssl_conf_authmode(&conf_, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_rng(&conf_, mbedtls_ctr_drbg_random, &drbg_);
        if (mbedtls_ssl_setup(&ssl_, &conf_) != 0) return false;
        if (mbedtls_ssl_set_hostname(&ssl_, host.c_str()) != 0) return false;
        mbedtls_ssl_set_bio(&ssl_, &fd_, mbedtls_net_send, mbedtls_net_recv, nullptr);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_);
        int rc;
        while ((rc = mbedtls_ssl_handshake(&ssl_)) != 0) {
            if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) return false;
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0 || !WaitFd(fd_, POLLIN | POLLOUT, (int)left)) return false;
        }
        handshake_done_ = true;
        return true;
    }
    int Read(uint8_t* buf, size_t len) override {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_);
        for (;;) {
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0 || !WaitFd(fd_, POLLIN | POLLOUT, (int)left)) return -1;
            int rc = mbedtls_ssl_read(&ssl_, buf, len);
            if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) return rc;
        }
    }
    int Write(const uint8_t* buf, size_t len) override {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_);
        for (;;) {
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0 || !WaitFd(fd_, POLLIN | POLLOUT, (int)left)) return -1;
            int rc = mbedtls_ssl_write(&ssl_, buf, len);
            if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) return rc;
        }
    }
    void Close() override {
        if (!initialized_) return;
        if (fd_ >= 0) {
            if (handshake_done_) {
                struct timeval tv = {0, 250000};
                setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                mbedtls_ssl_close_notify(&ssl_);
            }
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
    int timeout_ms_ = kHttpTimeoutMs;
    bool initialized_ = true;
    bool handshake_done_ = false;
    mbedtls_entropy_context entropy_;
    mbedtls_ctr_drbg_context drbg_;
    mbedtls_ssl_config conf_;
    mbedtls_ssl_context ssl_;
    mbedtls_x509_crt ca_;
};

}  // namespace

struct HttpClient::Impl {
    ~Impl() { Close(); }

    std::string host;
    uint16_t port = 0;
    std::string path;
    Transport* t = nullptr;

    bool Open(const std::string& url) {
        bool use_tls;
        std::string host_, path_;
        if (url.rfind("https://", 0) == 0) { use_tls = true; host_ = url.substr(8); }
        else if (url.rfind("http://", 0) == 0) { use_tls = false; host_ = url.substr(7); }
        else return false;

        size_t slash = host_.find('/');
        std::string auth = (slash == std::string::npos) ? host_ : host_.substr(0, slash);
        path_ = (slash == std::string::npos) ? "/" : host_.substr(slash);

        if (!auth.empty() && auth[0] == '[') {
            size_t closing = auth.find(']');
            if (closing == std::string::npos || closing == 1) return false;
            host = auth.substr(1, closing - 1);
            if (closing + 1 == auth.size()) {
                port = use_tls ? 443 : 80;
            } else if (auth[closing + 1] == ':' &&
                       ParsePort(auth.substr(closing + 2), &port)) {
                // 已解析带显式端口的 IPv6 地址。
            } else {
                return false;
            }
        } else {
            size_t colon = auth.rfind(':');
            if (colon != std::string::npos && auth.find(':') != colon) return false;
            if (colon != std::string::npos) {
                host = auth.substr(0, colon);
                if (!ParsePort(auth.substr(colon + 1), &port)) return false;
            } else {
                host = auth;
                port = use_tls ? 443 : 80;
            }
        }
        path = path_;
        if (host.empty() || host.find('\r') != std::string::npos || host.find('\n') != std::string::npos ||
            path.find('\r') != std::string::npos || path.find('\n') != std::string::npos) return false;

        t = use_tls ? (Transport*)new TlsTransport() : (Transport*)new FdTransport();
        if (!t->Connect(host, port, kHttpTimeoutMs)) {
            Close();
            return false;
        }
        return true;
    }

    bool WriteAll(const uint8_t* d, size_t n) {
        size_t off = 0;
        while (off < n) {
            int w = t->Write(d + off, n - off);
            if (w <= 0) return false;
            off += (size_t)w;
        }
        return true;
    }

    bool ReadLine(std::string* line, bool* eof) {
        line->clear();
        char c;
        int n;
        while ((n = t->Read((uint8_t*)&c, 1)) == 1) {
            if (c == '\n') return true;
            if (c != '\r') {
                if (line->size() >= kMaxHttpLine) return false;
                *line += c;
            }
        }
        *eof = (n == 0);
        return false;
    }

    bool ReadBody(size_t content_length, bool has_content_length, bool chunked, std::string* body) {
        body->clear();
        if (!chunked && has_content_length && content_length == 0) return true;
        if (!chunked && has_content_length && content_length > 0) {
            if (content_length > kMaxHttpBody) return false;
            body->resize(content_length);
            size_t got = 0;
            while (got < content_length) {
                int n = t->Read((uint8_t*)body->data() + got, content_length - got);
                if (n <= 0) break;
                got += (size_t)n;
            }
            body->resize(got);
            return got == content_length;
        }
        if (chunked) {
                // 读取分块，直到遇到长度为 0 的分块。
            while (true) {
                std::string line;
                bool eof = false;
                if (!ReadLine(&line, &eof)) return false;
                size_t extension = line.find(';');
                size_t chunk_size = 0;
                if (!ParseSize(line.substr(0, extension), 16, &chunk_size)) return false;
                if (chunk_size == 0) {
                    // 读取可选的尾部字段，直到遇到结束空行。
                    do {
                        if (!ReadLine(&line, &eof)) return false;
                    } while (!line.empty());
                    return true;
                }
                size_t before = body->size();
                if (chunk_size > kMaxHttpBody - before) return false;
                body->resize(before + chunk_size);
                size_t got = 0;
                while (got < chunk_size) {
                    int n = t->Read((uint8_t*)body->data() + before + got, chunk_size - got);
                    if (n <= 0) return false;
                    got += (size_t)n;
                }
                std::string crlf;
                bool e = false;
                if (!ReadLine(&crlf, &e) || !crlf.empty()) return false;
            }
            return true;
        }
        // 没有 Content-Length 时，读取直到 EOF。
        uint8_t buf[1024];
        while (true) {
            int n = t->Read(buf, sizeof(buf));
            if (n == 0) break;
            if (n < 0 || body->size() + (size_t)n > kMaxHttpBody) return false;
            body->append((const char*)buf, (size_t)n);
        }
        return true;
    }

    void Close() {
        if (t) { t->Close(); delete t; t = nullptr; }
    }
};

bool HttpClient::Request(const std::string& method, const std::string& url,
                         const std::map<std::string, std::string>& headers, const std::string& body,
                         HttpResponse* resp) {
    if (!resp) return false;
    Impl impl;
    if (!impl.Open(url)) {
        ZI_LOGE(TAG, "打开 HTTP 地址失败：%s", url.c_str());
        return false;
    }

    std::string req = method + " " + impl.path + " HTTP/1.1\r\n";
    const std::string host_header = impl.host.find(':') != std::string::npos
                                        ? "[" + impl.host + "]"
                                        : impl.host;
    req += "Host: " + host_header + "\r\n";
    req += "Connection: close\r\n";
    if (!body.empty() || method == "POST") {
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    for (const auto& h : headers) {
        if (h.first.empty() || h.first.find_first_of("\r\n:") != std::string::npos ||
            h.second.find_first_of("\r\n") != std::string::npos) {
            impl.Close();
            return false;
        }
        req += h.first + ": " + h.second + "\r\n";
    }
    req += "\r\n";

    if (!impl.WriteAll((const uint8_t*)req.data(), req.size())) return false;
    if (!body.empty() && !impl.WriteAll((const uint8_t*)body.data(), body.size())) return false;

    // 状态行
    {
        std::string line;
        bool eof = false;
        if (!impl.ReadLine(&line, &eof)) return false;
        // HTTP/1.x 空格 三位状态码 空格 原因短语。
        size_t s1 = line.find(' ');
        size_t s2 = s1 == std::string::npos ? std::string::npos : line.find(' ', s1 + 1);
        if (line.rfind("HTTP/", 0) != 0 || s1 == std::string::npos ||
            (s2 != std::string::npos && s2 != s1 + 4) ||
            (s2 == std::string::npos && line.size() != s1 + 4) ||
            line[s1 + 1] < '1' || line[s1 + 1] > '5' ||
            line[s1 + 2] < '0' || line[s1 + 2] > '9' ||
            line[s1 + 3] < '0' || line[s1 + 3] > '9') return false;
        resp->status = (line[s1 + 1] - '0') * 100 + (line[s1 + 2] - '0') * 10 +
                       (line[s1 + 3] - '0');
    }

    // 头部
    size_t content_length = 0;
    bool has_content_length = false;
    bool chunked = false;
    std::string header_block;
    while (true) {
        std::string line;
        bool eof = false;
        if (!impl.ReadLine(&line, &eof)) return false;
        if (line.empty()) break;  // 空行=头结束
        header_block += line + "\r\n";
        // 小写化键
        std::string low = line;
        for (auto& c : low) c = (char)tolower((unsigned char)c);
        if (low.rfind("content-length:", 0) == 0) {
            size_t parsed = 0;
            if (!ParseSize(line.substr(15), 10, &parsed) ||
                (has_content_length && parsed != content_length)) return false;
            content_length = parsed;
            has_content_length = true;
        } else if (low.rfind("transfer-encoding:", 0) == 0) {
            chunked = HeaderHasToken(line.substr(18), "chunked");
        }
    }
    resp->headers = header_block;
    // 拒绝有歧义的消息分帧，不自行选择解释方式。
    if (chunked && has_content_length) return false;
    return impl.ReadBody(content_length, has_content_length, chunked, &resp->body);
}

bool HttpClient::Get(const std::string& url, const std::map<std::string, std::string>& headers,
                     HttpResponse* resp) {
    HttpClient c;
    return c.Request("GET", url, headers, "", resp);
}

bool HttpClient::Post(const std::string& url, const std::map<std::string, std::string>& headers,
                      const std::string& body, HttpResponse* resp) {
    HttpClient c;
    return c.Request("POST", url, headers, body, resp);
}

}  // namespace ota
}  // namespace zhi
