#include "hal/hal_audio.h"

namespace zhi {
namespace hal {

AudioDevice* CreateAlsaAudioDevice();

namespace {

AudioDevice* (*g_factory)() = nullptr;

}  // namespace

void RegisterAudioDeviceFactory(AudioDevice* (*factory)()) { g_factory = factory; }

AudioDevice* CreateAudioDevice() {
    if (g_factory) return g_factory();
    return CreateAlsaAudioDevice();
}

}  // namespace hal
}  // namespace zhi
