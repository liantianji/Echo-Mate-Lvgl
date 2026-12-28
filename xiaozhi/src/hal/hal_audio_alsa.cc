#include "hal/hal_audio.h"

#include <alsa/asoundlib.h>
#include <dlfcn.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

#include "hal/hal_log.h"

namespace zhi {
namespace hal {
namespace {

class AlsaApi {
public:
    AlsaApi() {
        library_ = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
        if (!library_) {
            ZI_LOGE("haudio", "无法加载本机 ALSA 库 libasound.so.2：%s", dlerror());
            return;
        }
        ready = Bind(&open, "snd_pcm_open") && Bind(&close, "snd_pcm_close") &&
                Bind(&set_params, "snd_pcm_set_params") && Bind(&read, "snd_pcm_readi") &&
                Bind(&write, "snd_pcm_writei") && Bind(&wait, "snd_pcm_wait") &&
                Bind(&prepare, "snd_pcm_prepare") && Bind(&resume, "snd_pcm_resume") &&
                Bind(&drop, "snd_pcm_drop") && Bind(&error, "snd_strerror");
    }

    ~AlsaApi() { if (library_) dlclose(library_); }

    bool ready = false;
    decltype(&snd_pcm_open) open = nullptr;
    decltype(&snd_pcm_close) close = nullptr;
    decltype(&snd_pcm_set_params) set_params = nullptr;
    decltype(&snd_pcm_readi) read = nullptr;
    decltype(&snd_pcm_writei) write = nullptr;
    decltype(&snd_pcm_wait) wait = nullptr;
    decltype(&snd_pcm_prepare) prepare = nullptr;
    decltype(&snd_pcm_resume) resume = nullptr;
    decltype(&snd_pcm_drop) drop = nullptr;
    decltype(&snd_strerror) error = nullptr;

private:
    template <typename Function>
    bool Bind(Function* function, const char* name) {
        *function = reinterpret_cast<Function>(dlsym(library_, name));
        if (*function) return true;
        ZI_LOGE("haudio", "ALSA 库缺少接口 %s", name);
        return false;
    }

    void* library_ = nullptr;
};

AlsaApi& GetAlsaApi() {
    static AlsaApi api;
    return api;
}

class PcmStream {
public:
    explicit PcmStream(snd_pcm_stream_t direction) : direction_(direction) {}
    ~PcmStream() { Close(); }

    bool Configure(const AudioFormat& format, const std::string& device) {
        Close();
        std::lock_guard<std::mutex> lock(mutex_);
        format_ = format;
        device_ = device;
        enabled_ = true;
        const bool valid = OpenLocked();
        CloseLocked();
        enabled_ = valid;
        running_ = direction_ == SND_PCM_STREAM_PLAYBACK;
        return valid;
    }

    void Start() { running_ = true; }

    void Stop() {
        running_ = false;
        Interrupt();
    }

    void Interrupt() {
        ++generation_;
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_transfers_ == 0) {
            CloseLocked();
            interrupt_pending_ = false;
        } else {
            interrupt_pending_ = true;
        }
    }

    void Close() {
        running_ = false;
        ++generation_;
        std::unique_lock<std::mutex> lock(mutex_);
        enabled_ = false;
        idle_cv_.wait(lock, [this] { return active_transfers_ == 0; });
        CloseLocked();
    }

    bool Transfer(const uint8_t* output, uint8_t* input, size_t length, size_t* got) {
        if (got) *got = 0;
        const auto generation = generation_.load();
        const bool capture = direction_ == SND_PCM_STREAM_CAPTURE;
        snd_pcm_t* pcm = nullptr;
        size_t frame_bytes = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!enabled_ || !running_ || generation != generation_.load()) return false;
            const AudioFormat format = format_;
            frame_bytes = static_cast<size_t>(format.channels) * format.bits / 8;
            if (frame_bytes == 0 || length % frame_bytes != 0 ||
                (length && !output && !input)) return false;
            if (!length) return true;
            if (!OpenLocked()) return false;
            pcm = pcm_;
            ++active_transfers_;
        }
        auto& api = GetAlsaApi();
        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(capture ? 100 : 2000);
        size_t completed = 0;
        int recoveries = 0;
        bool broken = false;
        while (completed < length && running_ && generation == generation_.load()) {
            const size_t frames = (length - completed) / frame_bytes;
            const snd_pcm_sframes_t result = capture
                ? api.read(pcm, input + completed, frames)
                : api.write(pcm, output + completed, frames);
            if (result > 0) {
                if (static_cast<size_t>(result) > frames) {
                    broken = true;
                    break;
                }
                completed += static_cast<size_t>(result) * frame_bytes;
                recoveries = 0;
                if (capture) break;
                deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                continue;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                if (!capture) {
                    ZI_LOGE("haudio", "ALSA 播放等待超时：%s", device_.c_str());
                    broken = true;
                }
                break;
            }
            int error = static_cast<int>(result);
            if (error == -EINTR) continue;
            if (error == 0 || error == -EAGAIN) error = api.wait(pcm, 20);
            if (error >= 0 || error == -EINTR || error == -EAGAIN) continue;
            if (error == -EPIPE && ++recoveries <= 4) error = api.prepare(pcm);
            else if (error == -ESTRPIPE && ++recoveries <= 4) {
                error = api.resume(pcm);
                if (error == -EAGAIN) {
                    api.wait(pcm, 20);
                    --recoveries;
                    continue;
                }
                if (error < 0) error = api.prepare(pcm);
            }
            if (error >= 0) continue;
            ZI_LOGE("haudio", "ALSA %s失败：%s", capture ? "采集" : "播放", api.error(error));
            broken = true;
            break;
        }
        const bool cancelled = !running_ || generation != generation_.load();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if ((broken || interrupt_pending_) && pcm_ == pcm) {
                CloseLocked();
                interrupt_pending_ = false;
            }
            if (--active_transfers_ == 0) idle_cv_.notify_all();
        }
        if (cancelled || broken) return false;
        if (got) *got = completed;
        return completed > 0;
    }

private:
    bool OpenLocked() {
        if (pcm_) return true;
        auto& api = GetAlsaApi();
        if (!api.ready) return false;
        int error = api.open(&pcm_, device_.c_str(), direction_, SND_PCM_NONBLOCK);
        if (error >= 0) {
            const snd_pcm_format_t format = format_.bits == 16 ? SND_PCM_FORMAT_S16_LE
                : (format_.bits == 24 ? SND_PCM_FORMAT_S24_3LE : SND_PCM_FORMAT_S32_LE);
            error = api.set_params(pcm_, format, SND_PCM_ACCESS_RW_INTERLEAVED,
                                   format_.channels, format_.sample_rate, 1, 60000);
        }
        if (error >= 0) return true;
        ZI_LOGE("haudio", "打开 ALSA %s设备 %s 失败：%s",
                direction_ == SND_PCM_STREAM_CAPTURE ? "采集" : "播放",
                device_.c_str(), api.error(error));
        CloseLocked();
        return false;
    }

    void CloseLocked() {
        if (!pcm_) return;
        auto& api = GetAlsaApi();
        api.drop(pcm_);
        api.close(pcm_);
        pcm_ = nullptr;
    }

    snd_pcm_stream_t direction_;
    AudioFormat format_;
    std::string device_;
    std::mutex mutex_;
    std::condition_variable idle_cv_;
    std::atomic<uint64_t> generation_{0};
    std::atomic<bool> running_{false};
    bool enabled_ = false;
    bool interrupt_pending_ = false;
    size_t active_transfers_ = 0;
    snd_pcm_t* pcm_ = nullptr;
};

class AlsaAudioDevice final : public AudioDevice {
public:
    ~AlsaAudioDevice() override { Close(); }
    const AudioFormat& format() const override { return format_; }
    AudioSink* sink() override { return &sink_; }
    AudioSource* source() override { return &source_; }
    bool SupportsDuplex() const override { return true; }

    bool Open(const AudioFormat& format, const std::string& device) override {
        Close();
        if (format.sample_rate <= 0 || format.channels <= 0 || format.channels > 8 ||
            (format.bits != 16 && format.bits != 24 && format.bits != 32)) return false;
        const std::string name = device.empty() ? "default" : device;
        if (!GetAlsaApi().ready || !sink_.stream.Configure(format, name) ||
            !source_.stream.Configure(format, name)) {
            Close();
            return false;
        }
        format_ = format;
        ZI_LOGI("haudio", "原生 ALSA 音频已打开：设备=%s %dHz %d 声道 %d 位，无 aplay/arecord 管道",
                name.c_str(), format.sample_rate, format.channels, format.bits);
        return true;
    }

    void Close() override {
        source_.stream.Close();
        sink_.stream.Close();
    }

private:
    class Sink final : public AudioSink {
    public:
        bool Play(const uint8_t* data, size_t length) override {
            return stream.Transfer(data, nullptr, length, nullptr);
        }
        void Flush() override { stream.Interrupt(); }
        void Interrupt() override { stream.Interrupt(); }
        PcmStream stream{SND_PCM_STREAM_PLAYBACK};
    };

    class Source final : public AudioSource {
    public:
        bool Read(uint8_t* data, size_t length, size_t* got) override {
            return stream.Transfer(nullptr, data, length, got);
        }
        void Start() override { stream.Start(); }
        void Stop() override { stream.Stop(); }
        void Interrupt() override { stream.Stop(); }
        PcmStream stream{SND_PCM_STREAM_CAPTURE};
    };

    AudioFormat format_;
    Sink sink_;
    Source source_;
};

}

AudioDevice* CreateAlsaAudioDevice() { return new AlsaAudioDevice(); }

}
}
