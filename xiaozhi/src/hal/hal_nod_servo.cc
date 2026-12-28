#include "hal/hal_nod_servo.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>

#include "hal/hal_log.h"

#define TAG "nod-servo"

namespace zhi {
namespace hal {
namespace {

bool WriteText(const std::string& path, const std::string& value) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t offset = 0;
    bool ok = true;
    while (offset < value.size()) {
        const ssize_t written = ::write(fd, value.data() + offset, value.size() - offset);
        if (written > 0) offset += static_cast<size_t>(written);
        else if (written < 0 && errno == EINTR) continue;
        else { ok = false; break; }
    }
    if (::close(fd) != 0) ok = false;
    return ok;
}

bool EnvBool(const char* name, bool fallback) {
    const char* value = std::getenv(name);
    if (!value || !*value) return fallback;
    std::string normalized(value);
    for (char& c : normalized) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (normalized == "1" || normalized == "true" || normalized == "on" || normalized == "yes") return true;
    if (normalized == "0" || normalized == "false" || normalized == "off" || normalized == "no") return false;
    return fallback;
}

int EnvInt(const char* name, int fallback, int minimum, int maximum) {
    const char* value = std::getenv(name);
    if (!value || !*value) return fallback;
    char* end = nullptr;
    errno = 0;
    const long parsed = std::strtol(value, &end, 10);
    if (errno == ERANGE || !end || *end != '\0' || parsed < minimum || parsed > maximum) return fallback;
    return static_cast<int>(parsed);
}

}  // namespace

NodServoConfig NodServoConfigFromEnv() {
    NodServoConfig config;
    config.enabled = EnvBool("XIAOZHI_NOD_SERVO_ENABLED", config.enabled);
    config.gpio = EnvInt("XIAOZHI_NOD_SERVO_GPIO", config.gpio, 0, 4096);
    config.rest_angle = EnvInt("XIAOZHI_NOD_SERVO_REST_ANGLE", config.rest_angle, 0, 30);
    config.center_angle = EnvInt("XIAOZHI_NOD_SERVO_CENTER_ANGLE", config.center_angle, 0, 30);
    return config;
}

NodServo::NodServo(const NodServoConfig& config)
    : config_(config), next_change_(std::chrono::steady_clock::time_point::max()) {
    config_.min_angle = std::max(-180, std::min(180, config_.min_angle));
    config_.max_angle = std::max(config_.min_angle, std::min(180, config_.max_angle));
    config_.rest_angle = ClampAngle(config_.rest_angle);
    config_.center_angle = ClampAngle(config_.center_angle);
    config_.pulse_min_us = std::max(100, std::min(3000, config_.pulse_min_us));
    config_.pulse_max_us = std::max(config_.pulse_min_us, std::min(5000, config_.pulse_max_us));
    config_.period_us = std::max(5000, std::min(50000, config_.period_us));
    current_angle_ = config_.rest_angle;
}

NodServo::~NodServo() { Close(); }

std::string NodServo::ValuePath() const {
    return "/sys/class/gpio/gpio" + std::to_string(config_.gpio) + "/value";
}

std::string NodServo::DirectionPath() const {
    return "/sys/class/gpio/gpio" + std::to_string(config_.gpio) + "/direction";
}

bool NodServo::Open() {
    Close();
    const std::string gpio_dir = "/sys/class/gpio/gpio" + std::to_string(config_.gpio);
    if (::access(gpio_dir.c_str(), F_OK) != 0) {
        if (!WriteText("/sys/class/gpio/export", std::to_string(config_.gpio))) {
            ZI_LOGE(TAG, "导出 GPIO%d 失败：%s", config_.gpio, std::strerror(errno));
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        exported_ = true;
    }
    if (!WriteText(DirectionPath(), "out")) {
        ZI_LOGE(TAG, "设置 GPIO%d 输出失败：%s", config_.gpio, std::strerror(errno));
        Close();
        return false;
    }
    stop_.store(false, std::memory_order_release);
    current_angle_ = config_.rest_angle;
    next_change_ = std::chrono::steady_clock::time_point::max();
    try {
        thread_ = std::thread([this] { MotionLoop(); });
    } catch (...) {
        ZI_LOGE(TAG, "创建点头舵机线程失败");
        Close();
        return false;
    }
    ZI_LOGI(TAG, "点头舵机已就绪（持续 PWM）：GPIO%d 保持=%d° 中心=%d° 范围=%d..%d°",
            config_.gpio, config_.rest_angle, config_.center_angle, config_.min_angle,
            config_.max_angle);
    return true;
}

void NodServo::Close() {
    stop_.store(true, std::memory_order_release);
    if (thread_.joinable()) thread_.join();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        motions_.clear();
        next_change_ = std::chrono::steady_clock::time_point::max();
    }
    if (exported_) {
        WriteText("/sys/class/gpio/unexport", std::to_string(config_.gpio));
        exported_ = false;
    }
}

bool NodServo::IsReady() const { return ::access(ValuePath().c_str(), F_OK) == 0; }

int NodServo::ClampAngle(int angle) const {
    return std::max(config_.min_angle, std::min(config_.max_angle, angle));
}

bool NodServo::WritePulse(int angle) {
    angle = ClampAngle(angle);
    const int span = std::max(1, config_.max_angle - config_.min_angle);
    const int offset = angle - config_.min_angle;
    const int pulse_us = config_.pulse_min_us +
                         (config_.pulse_max_us - config_.pulse_min_us) * offset / span;
    const int high_us = std::max(1, pulse_us);
    const auto started = std::chrono::steady_clock::now();
    if (!WriteText(ValuePath(), "1")) return false;
    std::this_thread::sleep_for(std::chrono::microseconds(high_us));
    if (!WriteText(ValuePath(), "0")) return false;
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - started).count();
    const int remaining = config_.period_us - static_cast<int>(elapsed);
    if (remaining > 0) std::this_thread::sleep_for(std::chrono::microseconds(remaining));
    return true;
}

bool NodServo::QueueAngle(int angle, int dwell_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stop_.load(std::memory_order_acquire) || !IsReady() || motions_.size() >= 9) return false;
    motions_.push_back({ClampAngle(angle), dwell_ms});
    if (next_change_ == std::chrono::steady_clock::time_point::max())
        next_change_ = std::chrono::steady_clock::now();
    return true;
}

bool NodServo::QueueNod(int hold_ms) {
    hold_ms = std::max(0, std::min(5000, hold_ms));
    std::lock_guard<std::mutex> lock(mutex_);
    if (stop_.load(std::memory_order_acquire) || !IsReady() || motions_.size() + 3 > 12)
        return false;
    motions_.push_back({config_.rest_angle, hold_ms});
    motions_.push_back({config_.center_angle, hold_ms});
    motions_.push_back({config_.rest_angle, -1});
    if (next_change_ == std::chrono::steady_clock::time_point::max())
        next_change_ = std::chrono::steady_clock::now();
    return true;
}

void NodServo::MotionLoop() {
    while (!stop_.load(std::memory_order_acquire)) {
        int angle = config_.rest_angle;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto now = std::chrono::steady_clock::now();
            if (!motions_.empty() && now >= next_change_) {
                Motion motion = motions_.front();
                motions_.pop_front();
                current_angle_ = ClampAngle(motion.angle);
                next_change_ = motion.dwell_ms >= 0
                                   ? now + std::chrono::milliseconds(motion.dwell_ms)
                                   : std::chrono::steady_clock::time_point::max();
            }
            angle = current_angle_;
        }
        if (!WritePulse(angle)) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

}  // namespace hal
}  // namespace zhi
