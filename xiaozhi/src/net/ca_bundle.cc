#include "net/ca_bundle.h"

#include <cstddef>
#include <vector>

#include "hal/hal_log.h"

#define TAG "tls"

extern "C" const unsigned char zhi_eye_ca_bundle[];
#ifdef ZHI_EYE_CA_BUNDLE_HAS_SIZE
extern "C" const size_t zhi_eye_ca_bundle_size;
#else
extern "C" const unsigned char zhi_eye_ca_bundle_end[];
#endif

namespace zhi {
namespace net {

bool ParseEmbeddedCaBundle(mbedtls_x509_crt* ca) {
#if ZHI_EYE_CA_BUNDLE_HAS_SIZE
    const size_t size = zhi_eye_ca_bundle_size;
    if (!ca || size == 0) return false;
    std::vector<unsigned char> pem(zhi_eye_ca_bundle, zhi_eye_ca_bundle + size);
#else
    if (!ca || zhi_eye_ca_bundle_end <= zhi_eye_ca_bundle) return false;
    const size_t size = static_cast<size_t>(zhi_eye_ca_bundle_end - zhi_eye_ca_bundle);
    std::vector<unsigned char> pem(zhi_eye_ca_bundle, zhi_eye_ca_bundle_end);
#endif
    pem.push_back(0);
    const int result = mbedtls_x509_crt_parse(ca, pem.data(), pem.size());
    if (result < 0) {
        ZI_LOGE(TAG, "无法解析内置 CA 证书包");
        return false;
    }
    if (result > 0) ZI_LOGW(TAG, "内置 CA 证书包有 %d 个证书解析失败", result);
    ZI_LOGI(TAG, "TLS：使用内置 CA 证书包（%zu bytes）", size);
    return true;
}

}  // namespace net
}  // namespace zhi
