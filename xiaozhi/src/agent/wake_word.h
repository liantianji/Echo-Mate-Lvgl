#ifndef ZHI_EYE_AGENT_WAKE_WORD_H
#define ZHI_EYE_AGENT_WAKE_WORD_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace zhi {
namespace agent {

struct WakeWordConfig {
    bool enabled = false;
    std::string engine = "external";  // external 或 none
    // 必须与服务器配置的 wakeup_words 条目之一匹配。
    std::string phrase = "你好小智";
    // 外置串口唤醒模块。空闲无输出，精确匹配固定帧 98 00 01 99。
    std::string serial_device = "/dev/ttyS3";
    int serial_baud = 9600;
    int sample_rate = 16000;
    int channels = 1;
    int frame_ms = 20;
    // 进程启动时，在首次启用检测器前短暂丢弃麦克风 PCM。本地会话结束后使用
    // 重新启用延迟，避免将扬声器尾音或 ALSA 切换瞬态当作新的唤醒。
    // 显式设置为 0 可禁用对应保护；数值会由 Agent 限幅。
    int warmup_ms = 1000;
    int rearm_cooldown_ms = 2000;
    // 本地能量 VAD 参数。非 VAD 引擎会忽略这些字段。
    int vad_threshold = 600;
    int vad_start_ms = 320;
    int vad_release_ms = 240;
};

// 唤醒检测器的稳定边界。Agent 不依赖具体引擎的实现细节。
class WakeWordDetector {
public:
    virtual ~WakeWordDetector() = default;
    virtual bool Init(const WakeWordConfig& config) = 0;
    virtual bool Process(const int16_t* pcm, int samples_per_channel) = 0;
    virtual void Reset() = 0;
    virtual const char* name() const = 0;
};

using WakeWordDetectorFactory = WakeWordDetector* (*)();

void RegisterWakeWordDetectorFactory(const std::string& engine,
                                     WakeWordDetectorFactory factory);
std::unique_ptr<WakeWordDetector> CreateWakeWordDetector(const WakeWordConfig& config);

}  // namespace agent
}  // namespace zhi

#endif  // ZHI_EYE_AGENT_WAKE_WORD_H
