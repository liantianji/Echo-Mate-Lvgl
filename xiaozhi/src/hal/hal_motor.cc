#include "hal/hal_motor.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

#include "hal/hal_log.h"

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

#define TAG "motor"

namespace zhi {
namespace hal {

namespace {

constexpr int kPwmSlices = 10;
constexpr int kPwmSliceUs = 1000;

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

std::string GpioDirectory(const std::string& root, int gpio) {
    return root + "/gpio" + std::to_string(gpio);
}

}  // namespace

MotorConfig MotorConfigFromEnv() {
    MotorConfig config;
    config.enabled = EnvBool("XIAOZHI_MOTOR_ENABLED", true);
    config.motor1_ina = EnvInt("XIAOZHI_MOTOR1_INA", config.motor1_ina);
    config.motor1_inb = EnvInt("XIAOZHI_MOTOR1_INB", config.motor1_inb);
    config.motor2_ina = EnvInt("XIAOZHI_MOTOR2_INA", config.motor2_ina);
    config.motor2_inb = EnvInt("XIAOZHI_MOTOR2_INB", config.motor2_inb);
    config.sysfs_root = EnvString("XIAOZHI_MOTOR_SYSFS_ROOT", "/sys/class/gpio");
    config.max_duration_ms =
        std::max(50, std::min(60000, EnvInt("XIAOZHI_MOTOR_MAX_DURATION_MS", 2000)));
    return config;
}

MotorManager::MotorManager(const MotorConfig& config) : config_(config) {}

MotorManager::~MotorManager() { Close(); }

bool MotorManager::Open() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ready_) return true;
    if (!config_.enabled) return false;
    if (config_.sysfs_root.empty() || config_.motor1_ina < 0 || config_.motor1_inb < 0 ||
        config_.motor2_ina < 0 || config_.motor2_inb < 0) {
        ZI_LOGW(TAG, "电机 GPIO 配置无效");
        return false;
    }

    for (int i = 0; i < 2; ++i) {
        MotorState& motor = motors_[i];
        motor.action = MotorAction::kStop;
        motor.duty_slices = 0;
        motor.deadline_ms = 0;
        motor.last_ina = -1;
        motor.last_inb = -1;
        motor.ina.gpio = i == 0 ? config_.motor1_ina : config_.motor2_ina;
        motor.inb.gpio = i == 0 ? config_.motor1_inb : config_.motor2_inb;
        motor.ina.exported_by_us = false;
        motor.inb.exported_by_us = false;
        motor.ina.fd = -1;
        motor.inb.fd = -1;

        if (!ExportPin(&motor.ina) || !SetDirection(&motor.ina) || !OpenValue(&motor.ina) ||
            !ExportPin(&motor.inb) || !SetDirection(&motor.inb) || !OpenValue(&motor.inb)) {
            ZI_LOGW(TAG, "电机 %d GPIO 未就绪", i + 1);
            WriteStop(&motor);
            ::close(motor.ina.fd);
            ::close(motor.inb.fd);
            motor.ina.fd = -1;
            motor.inb.fd = -1;
            ClosePin(&motor.ina, motor.ina.exported_by_us);
            ClosePin(&motor.inb, motor.inb.exported_by_us);
            return false;
        }
        WriteStop(&motor);
    }

    stop_ = false;
    ready_ = true;
    try {
        worker_thread_ = std::thread([this] { WorkerLoop(); });
    } catch (const std::system_error& error) {
        ZI_LOGW(TAG, "启动电机 PWM 线程失败：%s", error.what());
        ready_ = false;
        for (int i = 0; i < 2; ++i) {
            WriteStop(&motors_[i]);
            ::close(motors_[i].ina.fd);
            ::close(motors_[i].inb.fd);
            motors_[i].ina.fd = -1;
            motors_[i].inb.fd = -1;
            ClosePin(&motors_[i].ina, motors_[i].ina.exported_by_us);
            ClosePin(&motors_[i].inb, motors_[i].inb.exported_by_us);
        }
        return false;
    }
    ZI_LOGI(TAG, "电机 HAL 已就绪：M1=%d/%d M2=%d/%d 最长 %d ms",
            config_.motor1_ina, config_.motor1_inb, config_.motor2_ina,
            config_.motor2_inb, config_.max_duration_ms);
    return true;
}

void MotorManager::Close() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ready_ && !worker_thread_.joinable()) return;
        stop_ = true;
    }
    if (worker_thread_.joinable()) worker_thread_.join();

    std::lock_guard<std::mutex> lock(mutex_);
    for (int i = 0; i < 2; ++i) {
        MotorState& motor = motors_[i];
        motor.action = MotorAction::kStop;
        motor.duty_slices = 0;
        motor.deadline_ms = 0;
        WriteStop(&motor);
        ::close(motor.ina.fd);
        ::close(motor.inb.fd);
        motor.ina.fd = -1;
        motor.inb.fd = -1;
        ClosePin(&motor.ina, motor.ina.exported_by_us);
        ClosePin(&motor.inb, motor.inb.exported_by_us);
        motor.ina.exported_by_us = false;
        motor.inb.exported_by_us = false;
    }
    ready_ = false;
    stop_ = false;
}

bool MotorManager::IsReady() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ready_;
}

bool MotorManager::Control(MotorTarget target, MotorAction action, int duty, int duration_ms) {
    if (!IsReady()) return false;
    duty = std::max(0, std::min(100, duty));
    duration_ms = std::max(0, duration_ms);
    const int duty_slices = action == MotorAction::kStop
                                ? 0
                                : action == MotorAction::kBrake
                                      ? kPwmSlices
                                      : std::max(0, std::min(kPwmSlices, duty * kPwmSlices / 100));
    const int64_t deadline = duration_ms > 0 ? MonotonicMillis() + duration_ms : 0;
    int indexes[2];
    size_t count = 0;
    if (target == MotorTarget::kBoth || target == MotorTarget::kLeft) indexes[count++] = 0;
    if (target == MotorTarget::kBoth || target == MotorTarget::kRight) indexes[count++] = 1;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ready_) return false;
        for (size_t i = 0; i < count; ++i) {
            MotorState& motor = motors_[indexes[i]];
            motor.action = action;
            motor.duty_slices = duty_slices;
            motor.deadline_ms = deadline;
        }
    }
    ZI_LOGI(TAG, "电机控制 action=%d target=%d duty=%d duration_ms=%d",
            static_cast<int>(action), static_cast<int>(target), duty, duration_ms);
    return true;
}

bool MotorManager::StopAll() {
    return Control(MotorTarget::kBoth, MotorAction::kStop, 0, 0);
}

bool MotorManager::ExportPin(MotorPin* pin) {
    if (!pin) return false;
    const std::string directory = GpioDirectory(config_.sysfs_root, pin->gpio);
    if (PathExists(directory)) return true;
    if (!WriteTextFile(config_.sysfs_root + "/export", std::to_string(pin->gpio))) {
        if (!PathExists(directory)) {
            ZI_LOGW(TAG, "导出 GPIO%d 失败：%s", pin->gpio, std::strerror(errno));
            return false;
        }
    } else {
        pin->exported_by_us = true;
    }

    for (int i = 0; i < 20; ++i) {
        if (PathExists(directory)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ZI_LOGW(TAG, "GPIO%d 导出后没有出现 sysfs 目录", pin->gpio);
    return false;
}

bool MotorManager::SetDirection(MotorPin* pin) {
    if (!pin) return false;
    if (WriteTextFile(GpioDirectory(config_.sysfs_root, pin->gpio) + "/direction", "out"))
        return true;
    ZI_LOGW(TAG, "设置 GPIO%d 为输出失败：%s", pin->gpio, std::strerror(errno));
    return false;
}

bool MotorManager::OpenValue(MotorPin* pin) {
    if (!pin) return false;
    const std::string path = GpioDirectory(config_.sysfs_root, pin->gpio) + "/value";
    pin->fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (pin->fd >= 0) return true;
    ZI_LOGW(TAG, "打开 GPIO%d value 失败：%s", pin->gpio, std::strerror(errno));
    return false;
}

bool MotorManager::WritePin(MotorPin* pin, int value, int last_value) {
    if (!pin || pin->fd < 0 || value == last_value) return true;
    const char text = value ? '1' : '0';
    while (true) {
        const ssize_t written = ::write(pin->fd, &text, 1);
        if (written == 1) return true;
        if (written < 0 && errno == EINTR) continue;
        ZI_LOGW(TAG, "写 GPIO%d 失败：%s", pin->gpio, std::strerror(errno));
        return false;
    }
}

void MotorManager::WriteStop(MotorState* motor) {
    if (!motor) return;
    WritePin(&motor->ina, 0, motor->last_ina);
    motor->last_ina = 0;
    WritePin(&motor->inb, 0, motor->last_inb);
    motor->last_inb = 0;
}

void MotorManager::ClosePin(MotorPin* pin, bool unexport) {
    if (!pin) return;
    if (unexport && pin->gpio >= 0) {
        WriteTextFile(config_.sysfs_root + "/unexport", std::to_string(pin->gpio));
    }
    pin->exported_by_us = false;
}

void MotorManager::WorkerLoop() {
    while (true) {
        MotorState active[2];
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_) break;
            const int64_t now = MonotonicMillis();
            for (int i = 0; i < 2; ++i) {
                if (motors_[i].deadline_ms > 0 && now >= motors_[i].deadline_ms) {
                    motors_[i].action = MotorAction::kStop;
                    motors_[i].duty_slices = 0;
                    motors_[i].deadline_ms = 0;
                }
                active[i] = motors_[i];
            }
        }

        for (int slice = 0; slice < kPwmSlices; ++slice) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stop_) break;
            }
            for (int i = 0; i < 2; ++i) {
                int ina = 0;
                int inb = 0;
                switch (active[i].action) {
                    // 板上接线极性和参考工程相反：正转写 INB，反转写 INA。
                    case MotorAction::kForward:
                        inb = slice < active[i].duty_slices;
                        break;
                    case MotorAction::kBackward:
                        ina = slice < active[i].duty_slices;
                        break;
                    case MotorAction::kBrake:
                        ina = 1;
                        inb = 1;
                        break;
                    case MotorAction::kStop:
                        break;
                }
                WritePin(&active[i].ina, ina, active[i].last_ina);
                active[i].last_ina = ina;
                WritePin(&active[i].inb, inb, active[i].last_inb);
                active[i].last_inb = inb;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(kPwmSliceUs));
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    for (int i = 0; i < 2; ++i) WriteStop(&motors_[i]);
}

int64_t MotorManager::MonotonicMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace hal
}  // namespace zhi
