#include "agent/voice_activity.h"

#include <cstddef>
#include <cstdint>

namespace zhi {
namespace agent {

bool EnergyVad::Init(int sample_rate, int channels, const BargeInConfig& config) {
    if (sample_rate <= 0 || channels <= 0 || config.threshold < 0 || config.start_frames <= 0 ||
        config.release_frames <= 0 || config.frame_ms <= 0) {
        return false;
    }
    int samples = sample_rate * config.frame_ms / 1000;
    if (samples <= 0) return false;

    std::lock_guard<std::mutex> lock(mutex_);
    threshold_ = config.threshold;
    start_frames_ = config.start_frames;
    release_frames_ = config.release_frames;
    channels_ = channels;
    frame_samples_ = samples;
    voiced_frames_ = 0;
    silent_frames_ = 0;
    last_level_ = 0;
    in_speech_ = false;
    return true;
}

void EnergyVad::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    voiced_frames_ = 0;
    silent_frames_ = 0;
    last_level_ = 0;
    in_speech_ = false;
}

bool EnergyVad::Process(const int16_t* pcm, int pcm_samples) {
    if (!pcm || pcm_samples <= 0) return false;

    std::lock_guard<std::mutex> lock(mutex_);

    uint64_t total = 0;
    const size_t count = (size_t)pcm_samples * channels_;
    for (size_t i = 0; i < count; ++i) {
        int32_t value = pcm[i];
        total += (uint32_t)(value < 0 ? -value : value);
    }
    last_level_ = (int)(total / count);

    if (last_level_ >= threshold_) {
        silent_frames_ = 0;
        if (voiced_frames_ < start_frames_) ++voiced_frames_;
        if (!in_speech_ && voiced_frames_ >= start_frames_) {
            in_speech_ = true;
            return true;
        }
        return false;
    }

    voiced_frames_ = 0;
    if (in_speech_ && ++silent_frames_ >= release_frames_) {
        in_speech_ = false;
        silent_frames_ = 0;
    }
    return false;
}

bool EnergyVad::in_speech() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return in_speech_;
}

int EnergyVad::last_level() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_level_;
}

int EnergyVad::frame_samples() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return frame_samples_;
}

}  // namespace agent
}  // namespace zhi
