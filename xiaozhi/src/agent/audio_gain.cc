#include "agent/audio_gain.h"

#include <algorithm>

namespace zhi {
namespace agent {

void ApplyPcm16Gain(int16_t* samples, size_t count, int volume_percent) {
    if (!samples || count == 0 || volume_percent >= 100) return;
    if (volume_percent <= 0) {
        std::fill_n(samples, count, int16_t{0});
        return;
    }

    for (size_t i = 0; i < count; ++i) {
        int32_t scaled = static_cast<int32_t>(samples[i]) * volume_percent;
        scaled += scaled >= 0 ? 50 : -50;
        samples[i] = static_cast<int16_t>(scaled / 100);
    }
}

}  // namespace agent
}  // namespace zhi
