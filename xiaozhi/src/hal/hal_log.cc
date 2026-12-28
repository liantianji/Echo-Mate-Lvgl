#include "hal/hal_log.h"

#include <cstdio>
#include <cstring>

namespace zhi {
namespace hal {

namespace {
LogLevel g_level = LogLevel::kInfo;

const char* LevelName(LogLevel level) {
    switch (level) {
        case LogLevel::kDebug: return "D";
        case LogLevel::kInfo: return "I";
        case LogLevel::kWarn: return "W";
        case LogLevel::kError: return "E";
        default: return "?";
    }
}
}  // namespace

void LogSetLevel(LogLevel level) { g_level = level; }

LogLevel LogGetLevel() { return g_level; }

void LogPrint(LogLevel level, const char* tag, const char* fmt, ...) {
    if (static_cast<int>(level) < static_cast<int>(g_level)) {
        return;
    }
    char prefix[64];
    snprintf(prefix, sizeof(prefix), "[%s][%s]", LevelName(level), tag);

    // 先输出前缀与时间（可选）。这里保持简单，刷写场景禁用时间戳以减少依赖。
    std::fprintf(stderr, "%s ", prefix);

    va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
}

}  // namespace hal
}  // namespace zhi
