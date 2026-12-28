# XiaoZhi LVGL9 native module

本目录是 Echo-Mate 中小智运行时的 **LVGL 9 原生集成代码**。

## 来源说明

小智运行时核心及 native port 参考并源自上游项目 ZhiBot：

- <https://github.com/Daofengql/ZhiBot>

本仓库在其基础上结合 Echo-Mate 的 LVGL 9 界面层做了 native 集成，并移除了上游独立版使用的
LVGL 8 显示实现，只保留接入 LVGL 9 所需的 runtime core、native bridge 和构建依赖。

## 包含内容

- `src/`：小智语音/联网/OTA/MCP/HAL 与 `src/port/xiaozhi_native_bridge.*`
- `cmake/zhibot_native.cmake`：把 `zhibot_core` 接入主 LVGL9 工程的配置
- `assets/certs/`：标准 CA 证书包，编译时嵌入程序
- `tools/embed_binary_c.py`：证书嵌入工具
- `third_party/cJSON/`、`third_party/mbedtls/`、`third_party/opus/`：运行依赖

## 明确不包含

- `third_party/lvgl/`（上游独立版使用的 LVGL 8.3.11）
- `src/display/lvgl_display.*`、`src/display/framebuffer_display.*` 等 LVGL8 显示层
- `src/display/lv_conf.h`、`src/main.cc` 等独立版 LVGL8 入口/配置
- 真实设备配置、绑定 token、设备密钥、聊天记录、照片或采集数据

LVGL9 界面由仓库根目录 `gui_app/` 中的 `ui_XiaozhiPage`、字体和表情图片提供；本目录只负责
小智 runtime、native bridge 与构建依赖。根目录 `CMakeLists.txt` 会优先加载
`xiaozhi/cmake/zhibot_native.cmake`。
