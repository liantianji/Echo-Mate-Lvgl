#ifndef ZHI_EYE_AGENT_EXTERNAL_WAKE_WORD_H
#define ZHI_EYE_AGENT_EXTERNAL_WAKE_WORD_H

namespace zhi {
namespace agent {

// 注册外置串口唤醒模块。模块在命中时向 UART 输出任意非空帧。
void RegisterExternalWakeWordDetectorFactory();

}  // namespace agent
}  // namespace zhi

#endif  // ZHI_EYE_AGENT_EXTERNAL_WAKE_WORD_H
