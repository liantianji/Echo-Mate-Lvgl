#ifndef ZHI_EYE_AGENT_AUDIO_CODEC_H
#define ZHI_EYE_AGENT_AUDIO_CODEC_H

#include <cstdint>
#include <mutex>

struct OpusEncoder;
struct OpusDecoder;

namespace zhi {
namespace agent {

// Opus 编解码封装，用于小智对话音频链路：
//   上行：PCM（int16）-> Encode() -> Opus 帧 -> 上传到服务器
//   下行：Opus 帧 -> Decode() -> PCM -> AudioSink 播放
// 编码器和解码器可配置为不同采样率；内部锁保证采集线程与收包线程并发使用安全。
class OpusCodec {
public:
    OpusCodec() = default;
    ~OpusCodec();

    OpusCodec(const OpusCodec&) = delete;
    OpusCodec& operator=(const OpusCodec&) = delete;

    // 初始化编码器和解码器。兼容上下行使用相同采样率的场景。
    bool Init(int sample_rate, int channels, int frame_ms);

    // 上行和下行采样率可不同，适配服务器 hello 协商结果。
    bool Init(int encode_sample_rate, int decode_sample_rate, int channels, int frame_ms);

    // 编码一帧 PCM（帧长 = sample_rate*frame_ms/1000 个采样）。返回 Opus 字节数（>0）；
    // 0 表示丢弃（静音压缩），<0 表示出错。
    int Encode(const int16_t* pcm, int frame_samples, uint8_t* out, int max_out);

    // 解码一帧 Opus。返回 PCM 采样数（可以小于帧长），<0 表示出错。
    int Decode(const uint8_t* opus, int len, int16_t* pcm, int max_samples);

    // 下行的最大 PCM 采样数（用于分配缓冲）。
    static int MaxFrameSamples(int sample_rate);

    int frame_samples() const { return frame_samples_; }
    int sample_rate() const { return encode_sample_rate_; }
    int encode_sample_rate() const { return encode_sample_rate_; }
    int decode_sample_rate() const { return decode_sample_rate_; }
    int channels() const { return channels_; }
    bool ready() const { return encoder_ && decoder_; }

private:
    static bool IsSupportedSampleRate(int sample_rate);

    OpusEncoder* encoder_ = nullptr;
    OpusDecoder* decoder_ = nullptr;
    int encode_sample_rate_ = 0;
    int decode_sample_rate_ = 0;
    int channels_ = 0;
    int frame_samples_ = 0;
    mutable std::mutex encoder_mutex_;
    mutable std::mutex decoder_mutex_;
};

}  // namespace agent
}  // namespace zhi

#endif  // ZHI_EYE_AGENT_AUDIO_CODEC_H
