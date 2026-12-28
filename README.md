# Echo-Mate-Lvgl

> 本仓库源自 Echo-Mate 项目：<https://github.com/No-Chicken/Echo-Mate>
> 其中小智 LVGL9 原生集成部分参考源自 ZhiBot：<https://github.com/Daofengql/ZhiBot>

Echo-Mate 项目中 LVGL 9 界面层及小智 LVGL9 原生集成代码的快照，主要用于界面代码的展示、备份和交流。

## 目录

- `gui_app/`：LVGL 界面页面、通用 UI 组件、字体与图像资源
- `xiaozhi/`：小智 LVGL9 原生集成 core、bridge 及构建依赖（不含 LVGL8 显示层）
- `common/motor_manager/`：软件 PWM 电机控制；MotorPage 中正转/反转默认运行 2 秒后自动停止
- `common/gpio_manager/`：`motor_manager` 直接依赖的 GPIO 封装
- `conf/`、`lv_conf.h`：LVGL 与设备界面配置
- `main.c`、`CMakeLists.txt`、`toolchain.cmake`：主程序入口与构建配置参考
- `gui_app/fonts/`：预生成的 LVGL 字体资源，其中包含 Alibaba PuHuiTi 3.0 字体

## 说明

本仓库包含 Echo-Mate 的 LVGL 9 界面层，以及接入该界面的小智 LVGL9 native core/bridge；不包含小智独立版使用的 LVGL 8.3.11 显示层。完整编译和运行还需要 Echo-Mate 主工程中的 LVGL 9.2、系统管理模块、AIChat/YOLO 接口及模型资源；真实设备配置、绑定 token、设备密钥、聊天记录和照片等私有数据均未包含在本仓库中。

如果需要集成回完整工程，请将本目录放回原 `DeskBot_demo` 工程中，并补齐主工程的依赖与配置后再编译。

## 字体许可

`ui_font_alipuhui16.c`、`ui_font_alipuhui20.c` 与 `xiaozhi_font_16.c` 中嵌入了 Alibaba PuHuiTi 3.0 字体的字形数据。Alibaba PuHuiTi 3.0 的版权归 Alibaba Group Holding Limited 及其关联公司所有，按官方 Alibaba Fonts 许可免费商用；详见 <https://www.alibabafonts.com/>。
