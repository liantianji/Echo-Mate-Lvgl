#ifndef ZHI_EYE_HAL_HAL_GPIO_LED_H
#define ZHI_EYE_HAL_HAL_GPIO_LED_H

#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

namespace zhi {
namespace hal {

enum class GpioLedPattern {
    kOff = 0,
    kOn,
    kBlinkSlow,
    kBlinkFast,
};

struct GpioLedConfig {
    bool enabled = false;
    int gpio = -1;
    bool active_low = false;
    std::string sysfs_root = "/sys/class/gpio";
    int slow_blink_ms = 700;
    int fast_blink_ms = 180;
};

// Reads the optional external status LED configuration from compile-time defaults
// and runtime environment variables.
GpioLedConfig GpioLedConfigFromEnv();

// Small sysfs GPIO LED HAL. The worker thread owns the blink timing so state
// transitions never block the audio, WebSocket, or UI threads.
class GpioLed {
public:
    explicit GpioLed(const GpioLedConfig& config = GpioLedConfig());
    ~GpioLed();

    GpioLed(const GpioLed&) = delete;
    GpioLed& operator=(const GpioLed&) = delete;

    bool Open();
    void Close();
    bool IsReady() const;
    bool SetPattern(GpioLedPattern pattern);

    const GpioLedConfig& config() const { return config_; }

private:
    bool ExportIfNeeded();
    bool WriteDirection();
    bool WriteLogicalValue(bool on);
    std::string GpioDirectory() const;
    std::string ValuePath() const;

    void WorkerLoop();

    GpioLedConfig config_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool ready_ = false;
    bool stop_ = false;
    bool exported_by_us_ = false;
    GpioLedPattern pattern_ = GpioLedPattern::kOff;
    std::thread worker_thread_;
};

}  // namespace hal
}  // namespace zhi

#endif  // ZHI_EYE_HAL_HAL_GPIO_LED_H
