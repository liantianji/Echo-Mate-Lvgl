#ifndef ZHI_EYE_HAL_SYSTEM_H
#define ZHI_EYE_HAL_SYSTEM_H

#include <cstdint>
#include <string>

namespace zhi {
namespace hal {

// 获取主网口 MAC 地址，返回大写无冒号十六进制（如 "AABBCCDDEEFF"）。
// 仿照 xiaozhi-esp32 的 GetMacAddress() 用作 Device-Id；找不到时返回空串。
std::string GetPrimaryMacAddress();

// 获取与本机网卡关联的 48 位 MAC（仅用于数字运算）。
bool GetPrimaryMac(uint8_t mac[6]);

// 获取主机名（硬件名称），找不到时返回默认值。
std::string GetHostname(const std::string& fallback = "zhibot");

// 获取稳定的 UUID 格式客户端 ID。优先使用 /etc/machine-id，避免依赖手工配置；
// 找不到 machine-id 时由主网卡 MAC 派生。
std::string GetClientId();

// 计算设备 ID：优先使用 MAC，否则回退到传入的备用值。
std::string GetDeviceId(const std::string& fallback);

}  // namespace hal
}  // namespace zhi

#endif  // ZHI_EYE_HAL_SYSTEM_H
