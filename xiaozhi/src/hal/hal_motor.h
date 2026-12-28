#ifndef ZHI_EYE_HAL_HAL_MOTOR_H
#define ZHI_EYE_HAL_HAL_MOTOR_H

#include <mutex>
#include <string>
#include <cstdint>
#include <thread>

namespace zhi {
namespace hal {

enum class MotorAction {
    kStop = 0,
    kForward = 1,
    kBackward = 2,
    kBrake = 3,
};

enum class MotorTarget {
    kBoth = 0,
    kLeft = 1,
    kRight = 2,
};

struct MotorConfig {
    bool enabled = true;
    int motor1_ina = 32;  // GPIO1_A0
    int motor1_inb = 33;  // GPIO1_A1
    int motor2_ina = 35;  // GPIO1_A3
    int motor2_inb = 36;  // GPIO1_A4
    std::string sysfs_root = "/sys/class/gpio";
    int max_duration_ms = 2000;
};

MotorConfig MotorConfigFromEnv();

// TC118S 双直流电机 HAL。使用 sysfs GPIO 和 100 Hz 软件 PWM；执行器线程
// 负责 PWM 输出和到时的自动停车，因此 MCP/UI 线程不会被定时等待阻塞。
class MotorManager {
public:
    explicit MotorManager(const MotorConfig& config = MotorConfig());
    ~MotorManager();

    MotorManager(const MotorManager&) = delete;
    MotorManager& operator=(const MotorManager&) = delete;

    bool Open();
    void Close();
    bool IsReady() const;

    // duty: 0..100；duration_ms: 0 表示持续运行，直到下一次 StopAll/Control。
    bool Control(MotorTarget target, MotorAction action, int duty, int duration_ms = 0);
    bool StopAll();

    const MotorConfig& config() const { return config_; }

private:
    struct MotorPin {
        int gpio = -1;
        bool exported_by_us = false;
        int fd = -1;
    };

    struct MotorState {
        MotorAction action = MotorAction::kStop;
        int duty_slices = 0;
        int64_t deadline_ms = 0;
        MotorPin ina;
        MotorPin inb;
        int last_ina = -1;
        int last_inb = -1;
    };

    bool ExportPin(MotorPin* pin);
    bool SetDirection(MotorPin* pin);
    bool OpenValue(MotorPin* pin);
    bool WritePin(MotorPin* pin, int value, int last_value);
    void WriteStop(MotorState* motor);
    void ClosePin(MotorPin* pin, bool unexport);
    void WorkerLoop();
    static int64_t MonotonicMillis();

    MotorConfig config_;
    mutable std::mutex mutex_;
    bool ready_ = false;
    bool stop_ = false;
    MotorState motors_[2];
    std::thread worker_thread_;
};

}  // namespace hal
}  // namespace zhi

#endif  // ZHI_EYE_HAL_HAL_MOTOR_H
