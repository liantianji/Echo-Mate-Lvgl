#ifndef ZHI_EYE_NET_CA_BUNDLE_H
#define ZHI_EYE_NET_CA_BUNDLE_H

#include <mbedtls/x509_crt.h>

namespace zhi {
namespace net {

// 解析构建时嵌入程序的 CA bundle。返回 false 表示证书资源不可用。
bool ParseEmbeddedCaBundle(mbedtls_x509_crt* ca);

}  // namespace net
}  // namespace zhi

#endif  // ZHI_EYE_NET_CA_BUNDLE_H
