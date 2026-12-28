# XiaoZhi LVGL9 native module

本目录是 Echo-Mate 中小智运行时的 **LVGL 9 原生集成代码**，来自 Echo-Mate 项目中的
LVGL9 native port，并参考/沿用上游 ZhiBot 的 runtime 代码：
<https://github.com/Daofengql/ZhiBot>。

## 包含内容

- `src/`：小智语音/联网/OTA/MCP/HAL 与 `src/port/xiaozhi_native_bridge.*`
- `cmake/zhibot_native.cmake`：把 `zhibot_core` 接入主 LVGL9 工程的配置
- `assets/certs/`：标准 CA 证书包，编译时嵌入程序
- `tools/embed_binary_c.py`、`tools/generate_xiaozhi_emotion_c.py`：资源生成工具
- `third_party/cJSON/`、`third_party/mbedtls/`、`third_party/opus/`：运行依赖

## 明确不包含

- `third_party/lvgl/`（上游独立版使用的 LVGL 8.3.11）
- `src/display/lvgl_display.*`、`src/display/framebuffer_display.*` 等 LVGL8 显示层
- `src/display/lv_conf.h`、`src/main.cc` 等独立版 LVGL8 入口/配置
- 真实设备配置、绑定 token、设备密钥、聊天记录、照片或采集数据

LVGL9 界面由仓库根目录 `gui_app/` 中的 `ui_XiaozhiPage`、字体和表情图片提供；本目录只负责
小智 runtime、native bridge 与构建依赖。根目录 `CMakeLists.txt` 会优先加载
`xiaozhi/cmake/zhibot_native.cmake`。
