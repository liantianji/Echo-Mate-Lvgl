#include "hal/hal_servo.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <termios.h>
#include <unistd.h>

#include "config/app_config.h"
#include "hal/hal_log.h"

#define TAG "servo"

namespace zhi {
namespace hal {

namespace {

struct ProtocolDefinition {
    ServoProtocolEncoder encoder = nullptr;
    ServoProtocolInitializer initializer = nullptr;
};

std::mutex& ProtocolMutex() {
    static std::mutex mutex;
    return mutex;
}

std::map<std::string, ProtocolDefinition>& Protocols() {
    static std::map<std::string, ProtocolDefinition> protocols;
    return protocols;
}

speed_t BaudConstant(int baud) {
    switch (baud) {
        case 9600: return B9600;
        case 19200: return B19200;
        case 38400: return B38400;
        case 57600: return B57600;
        case 115200: return B115200;
#ifdef B230400
        case 230400: return B230400;
#endif
#ifdef B460800
        case 460800: return B460800;
#endif
#ifdef B921600
        case 921600: return B921600;
#endif
        default: return 0;
    }
}

void AppendModbusCrc(std::vector<uint8_t>* frame) {
    if (!frame) return;
    uint16_t crc = 0xFFFF;
    for (uint8_t byte : *frame) {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc & 1) ? static_cast<uint16_t>((crc >> 1) ^ 0xA001)
                            : static_cast<uint16_t>(crc >> 1);
    }
    frame->push_back(static_cast<uint8_t>(crc & 0xFF));
    frame->push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));
}

bool EncodeJc2804Angle(int angle, std::vector<uint8_t>* frame) {
    if (!frame || angle < -360 || angle > 360) return false;

    // JC2804 的绝对位置单位为 0.01 度，数据按有符号 32 位大端整数发送。
    const int64_t scaled = static_cast<int64_t>(angle) * 100;
    const uint32_t position = static_cast<uint32_t>(static_cast<int32_t>(scaled));
    frame->assign({0x01, 0x10, 0x00, 0x23, 0x00, 0x02, 0x04,
                   static_cast<uint8_t>((position >> 24) & 0xFF),
                   static_cast<uint8_t>((position >> 16) & 0xFF),
                   static_cast<uint8_t>((position >> 8) & 0xFF),
                   static_cast<uint8_t>(position & 0xFF)});
    AppendModbusCrc(frame);
    return true;
}

bool InitializeJc2804(std::vector<uint8_t>* frame) {
    if (!frame) return false;
    // 校准和设零属于安装调试动作，不在启动时自动执行，避免上电产生意外运动。
    // 功能码 06，寄存器 0x00A2，写入 1：进入闭环控制。
    frame->assign({0x01, 0x06, 0x00, 0xA2, 0x00, 0x01});
    AppendModbusCrc(frame);
    return true;
}

void EnsureBuiltinProtocols() {
    static const bool registered = [] {
        std::lock_guard<std::mutex> lock(ProtocolMutex());
        if (Protocols().find("jc2804") == Protocols().end())
            Protocols()["jc2804"] = {&EncodeJc2804Angle, &InitializeJc2804};
        return true;
    }();
    (void)registered;
}

}  // namespace

ServoConfig ServoConfigFromEnv() {
    ServoConfig config;
    const char* device = std::getenv("XIAOZHI_SERVO_DEVICE");
    if (device && *device) config.device = device;

    const char* baud_text = std::getenv("XIAOZHI_SERVO_BAUD");
    if (baud_text && *baud_text) {
        char* end = nullptr;
        errno = 0;
        const long baud = std::strtol(baud_text, &end, 10);
        if (errno == 0 && end && *end == '\0' && baud > 0 && baud <= 1000000) {
            config.baud = static_cast<int>(baud);
        }
    }
    return config;
}

void RegisterServoProtocol(const std::string& name, ServoProtocolEncoder encoder,
                           ServoProtocolInitializer initializer) {
    if (name.empty() || name == "none") {
        ZI_LOGW(TAG, "拒绝注册保留或空的头部电机协议");
        return;
    }
    std::lock_guard<std::mutex> lock(ProtocolMutex());
    if (encoder) Protocols()[name] = {encoder, initializer};
    else Protocols().erase(name);
    ZI_LOGI(TAG, "头部电机协议 %s %s", name.c_str(), encoder ? "已注册" : "已移除");
}

HeadServo::HeadServo(const ServoConfig& config) : config_(config) {
    if (config_.min_angle > config_.max_angle) std::swap(config_.min_angle, config_.max_angle);
    config_.min_angle = std::max(-360, std::min(360, config_.min_angle));
    config_.max_angle = std::max(-360, std::min(360, config_.max_angle));
    config_.start_angle =
        std::max(config_.min_angle, std::min(config_.max_angle, config_.start_angle));
}

HeadServo::~HeadServo() { Close(); }

bool HeadServo::Open() {
    if (fd_ >= 0) return true;
    if (!config_.enabled) {
        ZI_LOGI(TAG, "头部电机已禁用");
        return false;
    }
    if (config_.protocol.empty() || config_.protocol == "none") {
        ZI_LOGW(TAG, "头部电机协议为 none，保持串口关闭");
        return false;
    }
    EnsureBuiltinProtocols();
    encoder_ = nullptr;
    initializer_ = nullptr;
    {
        std::lock_guard<std::mutex> lock(ProtocolMutex());
        auto it = Protocols().find(config_.protocol);
        if (it != Protocols().end()) {
            encoder_ = it->second.encoder;
            initializer_ = it->second.initializer;
        }
    }
    if (!encoder_) {
        ZI_LOGW(TAG, "未知的头部电机协议“%s”，保持串口关闭",
                config_.protocol.c_str());
        return false;
    }
    const speed_t baud = BaudConstant(config_.baud);
    if (!baud) {
        ZI_LOGW(TAG, "不支持的头部电机波特率 %d，保持串口关闭", config_.baud);
        encoder_ = nullptr;
        initializer_ = nullptr;
        return false;
    }
    if (config_.device.empty()) {
        ZI_LOGW(TAG, "头部电机设备为空，保持串口关闭");
        encoder_ = nullptr;
        initializer_ = nullptr;
        return false;
    }
    const int fd = ::open(config_.device.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        ZI_LOGW(TAG, "打开头部电机 %s 失败：%s", config_.device.c_str(), std::strerror(errno));
        encoder_ = nullptr;
        initializer_ = nullptr;
        return false;
    }
    termios tty{};
    if (tcgetattr(fd, &tty) < 0) {
        ZI_LOGW(TAG, "读取头部电机 termios 失败：%s", std::strerror(errno));
        ::close(fd);
        encoder_ = nullptr;
        initializer_ = nullptr;
        return false;
    }
    cfmakeraw(&tty);
    cfsetispeed(&tty, baud);
    cfsetospeed(&tty, baud);
    tty.c_cflag |= CLOCAL | CREAD;
    tty.c_cflag &= ~CSTOPB;
    tty.c_cflag &= ~CRTSCTS;
    tty.c_cflag &= ~PARENB;
    tty.c_cflag &= ~CSIZE;
    tty.c_cflag |= CS8;
    if (tcsetattr(fd, TCSANOW, &tty) < 0) {
        ZI_LOGW(TAG, "配置头部电机 termios 失败：%s", std::strerror(errno));
        ::close(fd);
        encoder_ = nullptr;
        initializer_ = nullptr;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fd_ = fd;
        stop_ = false;
    }
    bool initialized = true;
    if (initializer_) {
        std::vector<uint8_t> frame;
        initialized = initializer_(&frame) && !frame.empty();
        if (initialized) {
            std::lock_guard<std::mutex> lock(mutex_);
            initialized = WriteFrameLocked(frame);
            if (!initialized) fd_ = -1;
        }
    }
    if (initialized) {
        // JC2804 使用 Modbus RTU 风格帧。给进入闭环指令留出帧间隔后，再发送
        // 启动绝对位置；这里只移动到位置 0，不改写编码器机械零点。
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::vector<uint8_t> frame;
        initialized = encoder_(config_.start_angle, &frame) && !frame.empty();
        if (initialized) {
            std::lock_guard<std::mutex> lock(mutex_);
            initialized = WriteFrameLocked(frame);
            if (!initialized) fd_ = -1;
        }
    }
    if (!initialized) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (fd_ >= 0) fd_ = -1;
        }
        ::close(fd);
        encoder_ = nullptr;
        initializer_ = nullptr;
        ZI_LOGW(TAG, "头部电机初始化或启动位置发送失败，保持串口关闭");
        return false;
    }
    motion_thread_ = std::thread([this] { MotionLoop(); });
    ZI_LOGI(TAG, "头部电机已就绪：设备=%s 波特率=%d 协议=%s 角度=%d..%d 启动位置=%d°",
            config_.device.c_str(), config_.baud, config_.protocol.c_str(), config_.min_angle,
            config_.max_angle, config_.start_angle);
    return true;
}

void HeadServo::Close() {
    stop_ = true;
    motion_cv_.notify_all();
    if (motion_thread_.joinable()) motion_thread_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    encoder_ = nullptr;
    initializer_ = nullptr;
    motions_.clear();
}

bool HeadServo::IsReady() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return fd_ >= 0 && encoder_ != nullptr && !stop_.load();
}

int HeadServo::ClampAngle(int angle) const {
    return std::max(config_.min_angle, std::min(config_.max_angle, angle));
}

bool HeadServo::WriteAngle(int angle) {
    std::vector<uint8_t> frame;
    std::lock_guard<std::mutex> lock(mutex_);
    if (stop_.load(std::memory_order_acquire) || fd_ < 0 || !encoder_) return false;
    if (!encoder_(ClampAngle(angle), &frame) || frame.empty()) return false;
    return WriteFrameLocked(frame);
}

bool HeadServo::WriteFrameLocked(const std::vector<uint8_t>& frame) {
    if (fd_ < 0 || frame.empty()) return false;
    size_t offset = 0;
    while (offset < frame.size()) {
        const ssize_t n = ::write(fd_, frame.data() + offset, frame.size() - offset);
        if (n > 0) {
            offset += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && (errno == EINTR)) continue;
        // O_NONBLOCK 会将已满的 UART 缓冲区快速返回失败；调用方可在下一次动作
        // 周期重试，不会阻塞网络通信。
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return false;
        return false;
    }
    return true;
}

bool HeadServo::SetAngle(int angle) { return WriteAngle(angle); }

ServoConfig HeadServo::config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

bool HeadServo::SetLimits(int min_angle, int max_angle, int start_angle) {
    if (min_angle > max_angle) std::swap(min_angle, max_angle);
    min_angle = std::max(-360, std::min(360, min_angle));
    max_angle = std::max(-360, std::min(360, max_angle));
    start_angle = std::max(min_angle, std::min(max_angle, start_angle));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_.min_angle = min_angle;
        config_.max_angle = max_angle;
        config_.start_angle = start_angle;
    }
    return SetAngle(start_angle);
}

bool HeadServo::QueueHeadShake(int left_angle, int right_angle, int center_angle, int dwell_ms) {
    dwell_ms = std::max(0, std::min(5000, dwell_ms));
    std::lock_guard<std::mutex> lock(mutex_);
    if (stop_.load(std::memory_order_acquire) || fd_ < 0 || !encoder_ ||
        motions_.size() + 4 > 12)
        return false;
    motions_.push_back({ClampAngle(center_angle), dwell_ms});
    motions_.push_back({ClampAngle(left_angle), dwell_ms});
    motions_.push_back({ClampAngle(right_angle), dwell_ms});
    motions_.push_back({ClampAngle(center_angle), 0});
    motion_cv_.notify_one();
    return true;
}

bool HeadServo::QueueEmotion(const std::string& emotion, int center_angle) {
    std::string normalized;
    normalized.reserve(emotion.size());
    for (char c : emotion)
        normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    // 这些是服务器情绪标签，小幅左右摆动可以表达悲伤或担忧。在真实硬件上验证
    // 机械限位和协议前，保持动作幅度保守。
    if (normalized != "sad" && normalized != "crying" && normalized != "disappointed" &&
        normalized != "worried" && normalized != "scared" && normalized != "confused" &&
        normalized != "embarrassed")
        return false;
    const int offset = std::max(5, std::min(35, (config_.max_angle - config_.min_angle) / 8));
    return QueueHeadShake(center_angle - offset, center_angle + offset, center_angle, 220);
}

void HeadServo::MotionLoop() {
    while (!stop_.load(std::memory_order_acquire)) {
        Motion motion;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            motion_cv_.wait(lock, [this] {
                return stop_.load(std::memory_order_acquire) || !motions_.empty();
            });
            if (stop_.load(std::memory_order_acquire)) break;
            motion = motions_.front();
            motions_.pop_front();
        }
        WriteAngle(motion.angle);
        if (motion.dwell_ms > 0) {
            // 使用条件变量等待，使 Close() 可以中断停留时间。
            std::unique_lock<std::mutex> lock(mutex_);
            motion_cv_.wait_for(lock, std::chrono::milliseconds(motion.dwell_ms),
                                [this] { return stop_.load(std::memory_order_acquire); });
        }
    }
}

}  // namespace hal
}  // namespace zhi
