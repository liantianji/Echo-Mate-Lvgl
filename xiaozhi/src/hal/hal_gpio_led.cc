#include "hal/hal_gpio_led.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config/app_config.h"
#include "hal/hal_log.h"

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

#define TAG "gpio-led"

namespace zhi {
namespace hal {

namespace {

bool EnvBool(const char* name, bool fallback) {
    const char* value = std::getenv(name);
    if (!value || !*value) return fallback;
    return std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0 ||
           std::strcmp(value, "TRUE") == 0 || std::strcmp(value, "yes") == 0 ||
           std::strcmp(value, "on") == 0;
}

int EnvInt(const char* name, int fallback) {
    const char* value = std::getenv(name);
    if (!value || !*value) return fallback;
    char* end = nullptr;
    errno = 0;
    const long parsed = std::strtol(value, &end, 10);
    if (errno == ERANGE || !end || *end != '\0' || parsed < -2147483647L ||
        parsed > 2147483647L)
        return fallback;
    return static_cast<int>(parsed);
}

std::string EnvString(const char* name, const char* fallback) {
    const char* value = std::getenv(name);
    return value && *value ? std::string(value) : std::string(fallback ? fallback : "");
}

bool WriteTextFile(const std::string& path, const std::string& text) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t offset = 0;
    bool ok = true;
    while (offset < text.size()) {
        const ssize_t written = ::write(fd, text.data() + offset, text.size() - offset);
        if (written > 0) {
            offset += static_cast<size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) continue;
        ok = false;
        break;
    }
    ::close(fd);
    return ok;
}

bool PathExists(const std::string& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0;
}

}  // namespace

GpioLedConfig GpioLedConfigFromEnv() {
    GpioLedConfig config;
    config.enabled = EnvBool("XIAOZHI_LED_ENABLED", STATUS_LED_ENABLED != 0);
    config.gpio = EnvInt("XIAOZHI_LED_GPIO", STATUS_LED_GPIO);
    config.active_low = EnvBool("XIAOZHI_LED_ACTIVE_LOW", STATUS_LED_ACTIVE_LOW != 0);
    config.sysfs_root = EnvString("XIAOZHI_LED_SYSFS_ROOT", STATUS_LED_SYSFS_ROOT);
    config.slow_blink_ms = std::max(
        50, std::min(60000, EnvInt("XIAOZHI_LED_SLOW_BLINK_MS", STATUS_LED_SLOW_BLINK_MS)));
    config.fast_blink_ms = std::max(
        50, std::min(60000, EnvInt("XIAOZHI_LED_FAST_BLINK_MS", STATUS_LED_FAST_BLINK_MS)));
    if (config.gpio < -1) config.gpio = -1;
    return config;
}

GpioLed::GpioLed(const GpioLedConfig& config) : config_(config) {}

GpioLed::~GpioLed() { Close(); }

std::string GpioLed::GpioDirectory() const {
    return config_.sysfs_root + "/gpio" + std::to_string(config_.gpio);
}

std::string GpioLed::ValuePath() const { return GpioDirectory() + "/value"; }

bool GpioLed::ExportIfNeeded() {
    if (PathExists(GpioDirectory())) return true;
    const std::string export_path = config_.sysfs_root + "/export";
    if (!WriteTextFile(export_path, std::to_string(config_.gpio))) {
        if (!PathExists(GpioDirectory())) {
            ZI_LOGW(TAG, "导出 GPIO%d 失败：%s", config_.gpio, std::strerror(errno));
            return false;
        }
    } else {
        exported_by_us_ = true;
    }

    for (int i = 0; i < 20; ++i) {
        if (PathExists(GpioDirectory())) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ZI_LOGW(TAG, "GPIO%d 导出后没有出现 sysfs 目录", config_.gpio);
    return false;
}

bool GpioLed::WriteDirection() {
    const std::string direction_path = GpioDirectory() + "/direction";
    if (WriteTextFile(direction_path, "out")) return true;
    ZI_LOGW(TAG, "设置 GPIO%d 为输出失败：%s", config_.gpio, std::strerror(errno));
    return false;
}

bool GpioLed::WriteLogicalValue(bool on) {
    const bool physical_high = config_.active_low ? !on : on;
    if (WriteTextFile(ValuePath(), physical_high ? "1" : "0")) return true;
    ZI_LOGW(TAG, "写入 GPIO%d 电平失败：%s", config_.gpio, std::strerror(errno));
    return false;
}

bool GpioLed::Open() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ready_) return true;
    if (!config_.enabled) return false;
    if (config_.gpio < 0 || config_.sysfs_root.empty()) {
        ZI_LOGW(TAG, "LED 配置无效：gpio=%d sysfs_root=%s", config_.gpio,
                config_.sysfs_root.c_str());
        return false;
    }
    if (!ExportIfNeeded() || !WriteDirection() || !WriteLogicalValue(false)) {
        if (exported_by_us_) {
            WriteTextFile(config_.sysfs_root + "/unexport", std::to_string(config_.gpio));
            exported_by_us_ = false;
        }
        return false;
    }
    stop_ = false;
    pattern_ = GpioLedPattern::kOff;
    ready_ = true;
    worker_thread_ = std::thread([this] { WorkerLoop(); });
    ZI_LOGI(TAG, "外部 LED 已就绪：GPIO=%d 有效电平=%s", config_.gpio,
            config_.active_low ? "低" : "高");
    return true;
}

void GpioLed::Close() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ready_ && !worker_thread_.joinable()) return;
        stop_ = true;
        cv_.notify_all();
    }
    if (worker_thread_.joinable()) worker_thread_.join();

    std::lock_guard<std::mutex> lock(mutex_);
    if (ready_) WriteLogicalValue(false);
    ready_ = false;
    stop_ = false;
    pattern_ = GpioLedPattern::kOff;
    if (exported_by_us_) {
        WriteTextFile(config_.sysfs_root + "/unexport", std::to_string(config_.gpio));
        exported_by_us_ = false;
    }
}

bool GpioLed::IsReady() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ready_ && !stop_;
}

bool GpioLed::SetPattern(GpioLedPattern pattern) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ready_ || stop_) return false;
    if (pattern_ == pattern) return true;
    pattern_ = pattern;
    cv_.notify_all();
    return true;
}

void GpioLed::WorkerLoop() {
    bool output_on = false;
    GpioLedPattern active_pattern = GpioLedPattern::kOff;
    while (true) {
        GpioLedPattern pattern;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_) break;
            pattern = pattern_;
        }

        if (pattern != active_pattern) {
            active_pattern = pattern;
            output_on = pattern == GpioLedPattern::kOn;
        }
        if (pattern == GpioLedPattern::kOff) output_on = false;
        WriteLogicalValue(output_on);

        std::unique_lock<std::mutex> lock(mutex_);
        if (stop_) break;
        if (pattern == GpioLedPattern::kOff || pattern == GpioLedPattern::kOn) {
            cv_.wait(lock, [this, pattern] { return stop_ || pattern_ != pattern; });
        } else {
            const int interval_ms = pattern == GpioLedPattern::kBlinkFast
                                        ? config_.fast_blink_ms
                                        : config_.slow_blink_ms;
            cv_.wait_for(lock, std::chrono::milliseconds(interval_ms),
                         [this, pattern] { return stop_ || pattern_ != pattern; });
            if (!stop_ && pattern_ == pattern) output_on = !output_on;
        }
    }
    WriteLogicalValue(false);
}

}  // namespace hal
}  // namespace zhi
