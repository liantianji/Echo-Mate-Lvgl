#ifndef ZHI_EYE_HAL_LOG_H
#define ZHI_EYE_HAL_LOG_H

#include <cstdarg>

namespace zhi {
namespace hal {

enum class LogLevel { kDebug = 0, kInfo = 1, kWarn = 2, kError = 3, kNone = 4 };

// 设置全局最低日志级别（默认 kInfo）。
void LogSetLevel(LogLevel level);

LogLevel LogGetLevel();

// 将带模块名和级别的日志输出到 stderr。
void LogPrint(LogLevel level, const char* tag, const char* fmt, ...)
    __attribute__((format(printf, 3, 4)));

}  // namespace hal
}  // namespace zhi

// 便捷宏：每个源文件定义自己的 TAG。
#define ZI_LOG(level, tag, ...) ::zhi::hal::LogPrint(level, tag, __VA_ARGS__)
#define ZI_LOGD(tag, ...) ZI_LOG(::zhi::hal::LogLevel::kDebug, tag, __VA_ARGS__)
#define ZI_LOGI(tag, ...) ZI_LOG(::zhi::hal::LogLevel::kInfo, tag, __VA_ARGS__)
#define ZI_LOGW(tag, ...) ZI_LOG(::zhi::hal::LogLevel::kWarn, tag, __VA_ARGS__)
#define ZI_LOGE(tag, ...) ZI_LOG(::zhi::hal::LogLevel::kError, tag, __VA_ARGS__)

#endif  // ZHI_EYE_HAL_LOG_H
