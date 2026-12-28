#ifndef ZHI_EYE_AGENT_VOICE_ACTIVITY_H
#define ZHI_EYE_AGENT_VOICE_ACTIVITY_H

#include <cstdint>
#include <mutex>

namespace zhi {
namespace agent {

struct BargeInConfig {
    bool enabled = true;
    int threshold = 1200;       // 平均绝对振幅，16-bit PCM
    int start_frames = 2;       // 连续多少个 VAD 帧才触发打断
    int release_frames = 8;     // 连续静音多少帧才结束语音段
    int frame_ms = 20;           // VAD 帧长，与 Opus 帧长解耦
};

// 轻量能量 VAD。它只负责发现“用户开始说话”，不声称替代 AEC/神经 VAD。
// 适用于耳机或硬件 AEC；扬声器外放场景应由音频后端提供 AEC。
class EnergyVad {
public:
    EnergyVad() = default;

    bool Init(int sample_rate, int channels, const BargeInConfig& config);
    void Reset();

    // pcm_samples 是每通道采样数，PCM 为交错 int16。返回本帧是否刚检测到语音。
    bool Process(const int16_t* pcm, int pcm_samples);
    bool in_speech() const;
    int last_level() const;
    int frame_samples() const;

private:
    mutable std::mutex mutex_;
    int threshold_ = 1200;
    int start_frames_ = 2;
    int release_frames_ = 8;
    int channels_ = 1;
    int frame_samples_ = 320;
    int voiced_frames_ = 0;
    int silent_frames_ = 0;
    int last_level_ = 0;
    bool in_speech_ = false;
};

}  // namespace agent
}  // namespace zhi

#endif  // ZHI_EYE_AGENT_VOICE_ACTIVITY_H
