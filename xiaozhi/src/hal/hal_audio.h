#ifndef ZHI_EYE_HAL_AUDIO_H
#define ZHI_EYE_HAL_AUDIO_H

#include <cstddef>
#include <cstdint>
#include <string>

namespace zhi {
namespace hal {

// 音频采样格式（与设备树无关的抽象；实际采样率/通道由运行时协商）。
struct AudioFormat {
    int sample_rate = 16000;  // Hz
    int channels    = 1;
    int bits        = 16;
};

// 音频输出(播放)抽象。实现可对接 ALSA / tinyalsa 等板级后端。
class AudioSink {
public:
    virtual ~AudioSink() = default;

    // 播放一段 PCM 数据（线性 PCM，格式见 Open() 参数）。返回 true 表示已消费。
    virtual bool Play(const uint8_t* data, size_t len) = 0;

    // 停止播放/冲刷, 用于半双工切换。
    virtual void Flush() = 0;

    // 可选地中断一个正在阻塞的 Play()。真实 ALSA/tinyalsa 后端应实现，
    // 这样打断时 Flush() 不必等待一个完整的硬件 period。
    virtual void Interrupt() {}
};

// 音频输入(采集)抽象。
class AudioSource {
public:
    virtual ~AudioSource() = default;

    // 采集一段 PCM。返回 true 表示读取到 len 字节（或 *got 指定的字节数）。
    virtual bool Read(uint8_t* data, size_t len, size_t* got) = 0;

    // 开始/停止采集（半双工切换时需要停麦）。Stop() 必须尽快让阻塞 Read() 返回。
    virtual void Start() = 0;
    virtual void Stop() = 0;

    // 唤醒阻塞 Read() 的可选钩子，硬件后端可通过 shutdown()/事件 fd 实现。
    virtual void Interrupt() {}
};

// 统一的音频设备(含格式协商)。
class AudioDevice {
public:
    virtual ~AudioDevice() = default;

    virtual const AudioFormat& format() const = 0;
    virtual AudioSink*   sink()   = 0;
    virtual AudioSource* source() = 0;

    // 伪全双工能力声明。AEC=false 时，仅建议在耳机或物理隔音场景启用打断。
    virtual bool SupportsDuplex() const { return false; }
    virtual bool HasEchoCancellation() const { return false; }

    // 设备标识使用 ALSA 声卡或设备名称，或由板级 HAL 定义。
    virtual bool Open(const AudioFormat& fmt, const std::string& device) = 0;
    virtual void Close() = 0;
};

// 固定直接调用本机 libasound.so.2；不再提供命令式音频后端。
// 未指定设备时使用 ALSA 的 "default"。板级 HAL 可以注册自定义工厂。
AudioDevice* CreateAudioDevice();

// 注册自定义设备工厂（用于接入真实硬件，见 docs/hardware.md）。
void RegisterAudioDeviceFactory(AudioDevice* (*factory)());

}  // namespace hal
}  // namespace zhi

#endif  // ZHI_EYE_HAL_AUDIO_H
