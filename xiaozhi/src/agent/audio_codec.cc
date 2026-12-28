#include "agent/audio_codec.h"

#include <opus.h>

#include "hal/hal_log.h"

#define TAG "codec"

namespace zhi {
namespace agent {

OpusCodec::~OpusCodec() {
    std::scoped_lock<std::mutex, std::mutex> lock(encoder_mutex_, decoder_mutex_);
    if (encoder_) opus_encoder_destroy(encoder_);
    if (decoder_) opus_decoder_destroy(decoder_);
    encoder_ = nullptr;
    decoder_ = nullptr;
}

bool OpusCodec::IsSupportedSampleRate(int sample_rate) {
    return sample_rate == 8000 || sample_rate == 12000 || sample_rate == 16000 ||
           sample_rate == 24000 || sample_rate == 48000;
}

bool OpusCodec::Init(int sample_rate, int channels, int frame_ms) {
    return Init(sample_rate, sample_rate, channels, frame_ms);
}

bool OpusCodec::Init(int encode_sample_rate, int decode_sample_rate, int channels, int frame_ms) {
    if (!IsSupportedSampleRate(encode_sample_rate) || !IsSupportedSampleRate(decode_sample_rate) ||
        (channels != 1 && channels != 2) ||
        (frame_ms != 5 && frame_ms != 10 && frame_ms != 20 && frame_ms != 40 && frame_ms != 60)) {
        ZI_LOGE(TAG, "不支持的 Opus 格式：编码=%dHz 解码=%dHz 声道=%d 帧长=%dms", encode_sample_rate,
                decode_sample_rate, channels, frame_ms);
        return false;
    }

    std::scoped_lock<std::mutex, std::mutex> lock(encoder_mutex_, decoder_mutex_);
    if (encoder_) opus_encoder_destroy(encoder_);
    if (decoder_) opus_decoder_destroy(decoder_);
    encoder_ = nullptr;
    decoder_ = nullptr;

    int err = 0;
    encoder_ = opus_encoder_create(encode_sample_rate, channels, OPUS_APPLICATION_VOIP, &err);
    if (err != OPUS_OK || !encoder_) {
        ZI_LOGE(TAG, "Opus 编码器创建失败，错误码=%d", err);
        return false;
    }
    decoder_ = opus_decoder_create(decode_sample_rate, channels, &err);
    if (err != OPUS_OK || !decoder_) {
        ZI_LOGE(TAG, "Opus 解码器创建失败，错误码=%d", err);
        opus_encoder_destroy(encoder_);
        encoder_ = nullptr;
        return false;
    }
    opus_encoder_ctl(encoder_, OPUS_SET_BITRATE(24000));
    opus_encoder_ctl(encoder_, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(encoder_, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));

    encode_sample_rate_ = encode_sample_rate;
    decode_sample_rate_ = decode_sample_rate;
    channels_ = channels;
    frame_samples_ = encode_sample_rate * frame_ms / 1000;
    ZI_LOGI(TAG, "Opus 初始化：编码=%dHz 解码=%dHz 声道=%d 帧长=%dms（%d 个采样）", encode_sample_rate,
            decode_sample_rate, channels, frame_ms, frame_samples_);
    return true;
}

int OpusCodec::Encode(const int16_t* pcm, int frame_samples, uint8_t* out, int max_out) {
    std::lock_guard<std::mutex> lock(encoder_mutex_);
    if (!encoder_ || !pcm || !out || frame_samples <= 0 || max_out <= 0) return -1;
    return opus_encode(encoder_, pcm, frame_samples, out, max_out);
}

int OpusCodec::Decode(const uint8_t* opus, int len, int16_t* pcm, int max_samples) {
    std::lock_guard<std::mutex> lock(decoder_mutex_);
    if (!decoder_ || !opus || len <= 0 || !pcm || max_samples <= 0) return -1;
    return opus_decode(decoder_, opus, len, pcm, max_samples, 0);
}

int OpusCodec::MaxFrameSamples(int sample_rate) {
    // Opus 最大帧：48kHz 下为 120ms。
    return sample_rate * 120 / 1000;
}

}  // namespace agent
}  // namespace zhi
