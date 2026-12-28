# drivers — 板级硬件接入

`ZhiBot` 的语音、表情和动作体验最终要落到具体板卡上。本目录预留给板级音频等
具体驱动封装。音频默认在进程内动态调用 ALSA；如需替换为板级驱动，按
`docs/hardware.md` 注册板级 HAL。

MCP Server 已在 `src/mcp/` 实现，具体工具在 `src/agent/agent_app.cc` 注册。
