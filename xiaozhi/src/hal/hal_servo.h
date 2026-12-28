#ifndef ZHI_EYE_HAL_HAL_SERVO_H
#define ZHI_EYE_HAL_HAL_SERVO_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace zhi {
namespace hal {

// 头部电机配置。协议字段独立于串口参数；新增电机只需注册协议编码器，
// 不需要修改 Agent 或表情逻辑。
struct ServoConfig {
    bool enabled = true;
    std::string device = "/dev/ttyS4";
    int baud = 115200;
    std::string protocol = "jc2804";
    int min_angle = -30;
    int max_angle = 30;
    int start_angle = 0;
};

// 仅允许运行期覆盖设备节点和波特率；协议固定为 jc2804，角度由 UI 设置。
ServoConfig ServoConfigFromEnv();

// 将角度编码为目标电机协议帧。返回 false 表示协议不支持或编码失败。
using ServoProtocolEncoder = bool (*)(int angle, std::vector<uint8_t>* frame);

// 构造打开串口后需要发送的一次性初始化帧。没有初始化动作时传 nullptr。
using ServoProtocolInitializer = bool (*)(std::vector<uint8_t>* frame);

// 注册可替换的协议编码器。重复名称会覆盖旧实现；"none" 保留给安全禁用模式。
void RegisterServoProtocol(const std::string& name, ServoProtocolEncoder encoder,
                           ServoProtocolInitializer initializer = nullptr);

// 头部电机串口 HAL。当前 jc2804 是带编码器的闭环电机，不是 PWM 舵机；
// 这里保留 Servo 命名只是兼容现有 Agent 接口。未注册的协议不会打开设备，
// 更不会写入未知字节。
// SetAngle() 使用 O_NONBLOCK 串口写入，不会因串口阻塞 WebSocket 线程。
// QueueHeadShake() 将往返动作交给内部线程，适合在表情或网络回调中调用。
class HeadServo {
public:
    explicit HeadServo(const ServoConfig& config = ServoConfig());
    ~HeadServo();

    HeadServo(const HeadServo&) = delete;
    HeadServo& operator=(const HeadServo&) = delete;

    bool Open();
    void Close();
    bool IsReady() const;

    // 设置绝对角度（自动限幅到 config.min_angle..max_angle）。
    bool SetAngle(int angle);

    // 更新 UI 运行时设置的角度范围和中位角度，并移动到新的启动位置。
    bool SetLimits(int min_angle, int max_angle, int start_angle);

    // 排队执行中心、左、右、中心四段摇头动作。所有角度都经过安全限幅。
    bool QueueHeadShake(int left_angle, int right_angle, int center_angle, int dwell_ms = 180);

    // 按情绪名称排队一个保守的左右摆头动作。未知情绪不动作；调用方可继续
    // 使用 QueueHeadShake() 自定义动作。该方法只负责动作选择，不改变协议编码。
    bool QueueEmotion(const std::string& emotion, int center_angle = 0);

    ServoConfig config() const;

private:
    struct Motion {
        int angle = 0;
        int dwell_ms = 0;
    };

    void MotionLoop();
    bool WriteAngle(int angle);
    bool WriteFrameLocked(const std::vector<uint8_t>& frame);
    int ClampAngle(int angle) const;

    ServoConfig config_;
    ServoProtocolEncoder encoder_ = nullptr;
    ServoProtocolInitializer initializer_ = nullptr;
    int fd_ = -1;
    mutable std::mutex mutex_;
    std::atomic<bool> stop_{false};
    std::condition_variable motion_cv_;
    std::deque<Motion> motions_;
    std::thread motion_thread_;
};

}  // namespace hal
}  // namespace zhi

#endif  // ZHI_EYE_HAL_HAL_SERVO_H
