#include "agent/external_wake_word.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <algorithm>
#include <iterator>
#include <string>
#include <vector>
#include <termios.h>
#include <unistd.h>

#include "agent/wake_word.h"
#include "hal/hal_log.h"

#define TAG "wake-ext"

namespace zhi {
namespace agent {
namespace {

constexpr uint8_t kWakeFrame[] = {0x98, 0x00, 0x01, 0x99};

speed_t BaudConstant(int baud) {
    switch (baud) {
        case 9600: return B9600;
        case 19200: return B19200;
        case 38400: return B38400;
        case 57600: return B57600;
        case 115200: return B115200;
        default: return 0;
    }
}

class ExternalWakeWordDetector final : public WakeWordDetector {
public:
    ~ExternalWakeWordDetector() override { Close(); }

    bool Init(const WakeWordConfig& config) override {
        Close();
        const speed_t speed = BaudConstant(config.serial_baud);
        if (config.serial_device.empty() || speed == 0) {
            ZI_LOGE(TAG, "外置唤醒串口配置无效：%s @ %d", config.serial_device.c_str(),
                    config.serial_baud);
            return false;
        }
        fd_ = ::open(config.serial_device.c_str(), O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (fd_ < 0) {
            ZI_LOGE(TAG, "无法打开外置唤醒串口 %s：%s", config.serial_device.c_str(),
                    std::strerror(errno));
            return false;
        }
        struct termios attrs {};
        if (tcgetattr(fd_, &attrs) != 0) {
            ZI_LOGE(TAG, "读取外置唤醒串口参数失败：%s", std::strerror(errno));
            Close();
            return false;
        }
        attrs.c_iflag = IGNBRK;
        attrs.c_oflag = 0;
        attrs.c_cflag = CS8 | CLOCAL | CREAD;
        attrs.c_lflag = 0;
        attrs.c_cc[VMIN] = 0;
        attrs.c_cc[VTIME] = 0;
        if (cfsetispeed(&attrs, speed) != 0 || cfsetospeed(&attrs, speed) != 0 ||
            tcsetattr(fd_, TCSANOW, &attrs) != 0) {
            ZI_LOGE(TAG, "设置外置唤醒串口失败：%s", std::strerror(errno));
            Close();
            return false;
        }
        tcflush(fd_, TCIOFLUSH);
        ZI_LOGI(TAG, "外置唤醒已就绪：%s @ %d 8N1，协议帧 98 00 01 99",
                config.serial_device.c_str(), config.serial_baud);
        return true;
    }

    bool Process(const int16_t*, int) override {
        if (fd_ < 0) return false;
        uint8_t buffer[256];
        for (;;) {
            const ssize_t count = ::read(fd_, buffer, sizeof(buffer));
            if (count > 0) {
                rx_buffer_.insert(rx_buffer_.end(), buffer, buffer + count);
                if (rx_buffer_.size() > 64)
                    rx_buffer_.erase(rx_buffer_.begin(), rx_buffer_.end() - 32);
                continue;
            }
            if (count == 0) break;
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (!error_logged_) ZI_LOGE(TAG, "读取外置唤醒串口失败：%s", std::strerror(errno));
            error_logged_ = true;
            return false;
        }
        const auto found = std::search(rx_buffer_.begin(), rx_buffer_.end(),
                                       std::begin(kWakeFrame), std::end(kWakeFrame));
        if (found == rx_buffer_.end()) return false;
        rx_buffer_.erase(rx_buffer_.begin(), found + sizeof(kWakeFrame));
        error_logged_ = false;
        return true;
    }

    void Reset() override {
        rx_buffer_.clear();
        if (fd_ >= 0) tcflush(fd_, TCIFLUSH);
    }
    const char* name() const override { return "external"; }

private:
    void Close() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        error_logged_ = false;
    }

    int fd_ = -1;
    std::vector<uint8_t> rx_buffer_;
    bool error_logged_ = false;
};

WakeWordDetector* CreateExternalWakeWordDetector() {
    return new ExternalWakeWordDetector();
}

}  // namespace

void RegisterExternalWakeWordDetectorFactory() {
    RegisterWakeWordDetectorFactory("external", &CreateExternalWakeWordDetector);
    ZI_LOGI(TAG, "外置串口唤醒工厂已注册");
}

}  // namespace agent
}  // namespace zhi
