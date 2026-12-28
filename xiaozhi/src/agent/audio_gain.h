#ifndef ZHI_EYE_AGENT_AUDIO_GAIN_H
#define ZHI_EYE_AGENT_AUDIO_GAIN_H

#include <cstddef>
#include <cstdint>

namespace zhi {
namespace agent {

// Applies attenuation to signed 16-bit PCM in place. Values at or above 100
// preserve the samples; values at or below zero produce silence.
void ApplyPcm16Gain(int16_t* samples, size_t count, int volume_percent);

}  // namespace agent
}  // namespace zhi

#endif  // ZHI_EYE_AGENT_AUDIO_GAIN_H
