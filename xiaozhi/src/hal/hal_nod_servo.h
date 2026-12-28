#ifndef ZHI_EYE_HAL_HAL_NOD_SERVO_H
#define ZHI_EYE_HAL_HAL_NOD_SERVO_H

#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

namespace zhi {
namespace hal {

struct NodServoConfig {
    bool enabled = true;
    int gpio = 145;
    int min_angle = 0;
    int max_angle = 30;
    int rest_angle = 0;
    int center_angle = 15;
    int pulse_min_us = 500;
    int pulse_max_us = 2500;
    int period_us = 20000;
};

NodServoConfig NodServoConfigFromEnv();

// 普通 GPIO 软件 PWM。工作线程持续输出 50 Hz，即使保持角度也不会停止。
class NodServo {
public:
    explicit NodServo(const NodServoConfig& config = NodServoConfig());
    ~NodServo();
    NodServo(const NodServo&) = delete;
    NodServo& operator=(const NodServo&) = delete;

    bool Open();
    void Close();
    bool IsReady() const;
    int ClampAngle(int angle) const;
    bool QueueAngle(int angle, int dwell_ms = -1);
    bool QueueNod(int hold_ms = 500);
    const NodServoConfig& config() const { return config_; }

private:
    struct Motion { int angle = 0; int dwell_ms = 0; };
    void MotionLoop();
    bool WritePulse(int angle);
    std::string ValuePath() const;
    std::string DirectionPath() const;

    NodServoConfig config_;
    bool exported_ = false;
    int current_angle_ = 0;
    std::chrono::steady_clock::time_point next_change_;
    mutable std::mutex mutex_;
    std::deque<Motion> motions_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
};

}  // namespace hal
}  // namespace zhi

#endif  // ZHI_EYE_HAL_HAL_NOD_SERVO_H
