#include "agent/vad_wake_word.h"

#include <cstdlib>
#include <cerrno>

#include "agent/voice_activity.h"
#include "agent/wake_word.h"
#include "hal/hal_log.h"

#define TAG "wake-vad"

namespace zhi {
namespace agent {
namespace {

constexpr int kDefaultVadThreshold = 600;
constexpr int kDefaultStartMs = 320;
constexpr int kDefaultReleaseMs = 240;

class VadWakeWordDetector final : public WakeWordDetector {
public:
    bool Init(const WakeWordConfig& config) override {
        const int frame_ms = config.frame_ms > 0 ? config.frame_ms : 20;
        BargeInConfig vad_config;
        vad_config.enabled = true;
        vad_config.frame_ms = frame_ms;
        vad_config.threshold = config.vad_threshold > 0 ? config.vad_threshold : kDefaultVadThreshold;
        const int start_ms = config.vad_start_ms > 0 ? config.vad_start_ms : kDefaultStartMs;
        const int release_ms = config.vad_release_ms > 0 ? config.vad_release_ms : kDefaultReleaseMs;
        vad_config.start_frames = (start_ms + frame_ms - 1) / frame_ms;
        vad_config.release_frames = (release_ms + frame_ms - 1) / frame_ms;
        debug_threshold_ = vad_config.threshold;
        if (!vad_.Init(config.sample_rate, config.channels, vad_config)) {
            ZI_LOGE(TAG, "本地 VAD 初始化失败");
            return false;
        }
        ZI_LOGI(TAG,
                "本地 VAD 唤醒就绪：阈值=%d 触发=%dms 释放=%dms",
                vad_config.threshold, vad_config.start_frames * frame_ms,
                vad_config.release_frames * frame_ms);
        return true;
    }

    bool Process(const int16_t* pcm, int samples_per_channel) override {
        const bool detected = vad_.Process(pcm, samples_per_channel);
        if (++debug_frame_count_ >= 50) {
            debug_frame_count_ = 0;
            ZI_LOGI(TAG, "VAD level=%d speech=%d threshold=%d",
                    vad_.last_level(), vad_.in_speech() ? 1 : 0, debug_threshold_);
        }
        return detected;
    }

    void Reset() override { vad_.Reset(); }
    const char* name() const override { return "vad"; }

private:
    EnergyVad vad_;
    int debug_threshold_ = 0;
    int debug_frame_count_ = 0;
};

WakeWordDetector* CreateVadWakeWordDetector() {
    return new VadWakeWordDetector();
}

}  // namespace

void RegisterVadWakeWordDetectorFactory() {
    RegisterWakeWordDetectorFactory("vad", &CreateVadWakeWordDetector);
    ZI_LOGI(TAG, "本地 VAD 唤醒工厂已注册");
}

}  // namespace agent
}  // namespace zhi
