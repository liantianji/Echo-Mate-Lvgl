# mcp — 语音陪伴设备能力

这里把 `ZhiBot` 这款小智 AI 语音陪伴设备的能力注册为工具，交给云端 AI 调用。
例如设备可以返回自身状态、拍照或执行重启。

- 协议：在 WebSocket 的 `{"type":"mcp","payload":<JSON-RPC 2.0>}` 上承载，见
  [`docs/protocol.md`](../../docs/protocol.md)。
- 核心：`mcp_server.{h,cc}`
- 工具注册：`src/agent/agent_app.cc` 的 `SetupMcp()`
  - `self.get_device_status` —— 设备状态
  - `self.camera.take_photo` —— 拍照并上传视觉服务
  - `self.display.set_emotion` —— 切换屏幕表情
  - `self.head_servo.shake_head` —— 左右摇头一次
  - `self.head_servo.set_yaw_angle` —— 设置摇头绝对角度
  - `self.head_servo.nod` —— 点头一次
  - `self.head_servo.set_pitch_angle` —— 设置点头绝对角度
  - `self.reboot` —— 重启

左右摇头工具只在设置页开启 JC2804 且串口可用时注册；点头工具由
`XIAOZHI_NOD_SERVO_ENABLED` 独立控制。各工具的参数、行为和错误码见
[`docs/protocol.md`](../../docs/protocol.md) 的「已注册工具」一节。
