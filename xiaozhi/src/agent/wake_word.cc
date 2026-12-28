#include "agent/wake_word.h"

#include <map>
#include <mutex>
#include <string>

namespace zhi {
namespace agent {

namespace {

std::mutex g_factory_mutex;
std::map<std::string, WakeWordDetectorFactory> g_factories;

}  // namespace

void RegisterWakeWordDetectorFactory(const std::string& engine,
                                     WakeWordDetectorFactory factory) {
    if (engine.empty() || !factory) return;
    std::lock_guard<std::mutex> lock(g_factory_mutex);
    g_factories[engine] = factory;
}

std::unique_ptr<WakeWordDetector> CreateWakeWordDetector(const WakeWordConfig& config) {
    if (!config.enabled || config.engine.empty() || config.engine == "none") return nullptr;
    if (config.sample_rate <= 0 || config.channels <= 0 || config.frame_ms <= 0) return nullptr;
    WakeWordDetectorFactory factory = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_factory_mutex);
        const auto found = g_factories.find(config.engine);
        if (found != g_factories.end()) factory = found->second;
    }
    if (!factory) return nullptr;
    std::unique_ptr<WakeWordDetector> detector(factory());
    return detector && detector->Init(config) ? std::move(detector) : nullptr;
}

}  // namespace agent
}  // namespace zhi
