#ifndef ZHI_EYE_AGENT_VAD_WAKE_WORD_H
#define ZHI_EYE_AGENT_VAD_WAKE_WORD_H

namespace zhi {
namespace agent {

// 注册本地语音活动唤醒。它检测持续人声/有效声并复用 Agent 的唤醒会话；
// 这不是关键词识别，因此任何持续语音（包括“Echo”）都能唤醒。
void RegisterVadWakeWordDetectorFactory();

}  // namespace agent
}  // namespace zhi

#endif  // ZHI_EYE_AGENT_VAD_WAKE_WORD_H
