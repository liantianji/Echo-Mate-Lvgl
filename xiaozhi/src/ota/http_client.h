#ifndef ZHI_EYE_OTA_HTTP_CLIENT_H
#define ZHI_EYE_OTA_HTTP_CLIENT_H

#include <cstdint>
#include <map>
#include <string>

namespace zhi {
namespace ota {

struct HttpResponse {
    int status = 0;
    std::string headers;  // 原始响应头(含 \r\n)
    std::string body;     // 响应体(已解码 chunked/按 Content-Length)
};

// 极简 HTTP(S) 客户端。
//   HTTPS 使用 mbedTLS；HTTP 使用裸 socket。仅执行一次性请求（Connection: close）。
class HttpClient {
public:
    bool Request(const std::string& method, const std::string& url,
                 const std::map<std::string, std::string>& headers, const std::string& body,
                 HttpResponse* resp);

    static bool Get(const std::string& url, const std::map<std::string, std::string>& headers,
                    HttpResponse* resp);
    static bool Post(const std::string& url, const std::map<std::string, std::string>& headers,
                     const std::string& body, HttpResponse* resp);

private:
    struct Impl;
};

}  // namespace ota
}  // namespace zhi

#endif  // ZHI_EYE_OTA_HTTP_CLIENT_H
