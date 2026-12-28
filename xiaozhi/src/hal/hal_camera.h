#ifndef ZHI_EYE_HAL_CAMERA_H
#define ZHI_EYE_HAL_CAMERA_H

#include <cstdint>
#include <string>
#include <vector>

namespace zhi {
namespace hal {

// 采集帧的通用 RGB24 表示。驱动提供原生压缩帧时，某些摄像头后端还会填充
// jpeg/encoded_mime；调用方应优先使用该缓冲区上传网络，否则回退到 rgb。
struct CameraFrame {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgb;       // width * height * 3, R-G-B order
    std::vector<uint8_t> jpeg;      // optional native JPEG payload
    std::string encoded_mime;       // MIME type for jpeg/other encoded data
};

// 由 V4L2 能力枚举得到的设备、像素格式和分辨率组合。
struct CameraMode {
    std::string device;
    std::string format;
    int width = 0;
    int height = 0;
};

// 摄像头抽象：打开设备、采集一帧并关闭设备。默认 V4L2 实现独立于 MCP 和 UI
// 层，因此可以替换为板级驱动而无需修改应用。
class CameraDevice {
public:
    virtual ~CameraDevice() = default;

    virtual bool Open(const CameraMode& mode) = 0;
    virtual bool CaptureFrame(CameraFrame* frame) = 0;
    virtual void Close() = 0;
};

// 扫描 /dev/video0..63，返回驱动声明的格式和分辨率组合。
std::vector<CameraMode> EnumerateCameraModes();

// 使用 UI 选择的明确模式创建 V4L2 摄像头后端。
CameraDevice* CreateCameraDevice(const CameraMode& mode);

// 将 RGB 帧编码为二进制 PPM（P6）图像。对于 V4L2 驱动提供 YUYV 但没有硬件
// JPEG 编码器的板卡，保留 PPM 作为无依赖回退。视觉接口可以适配此 MIME 类型，
// 或由板级 JPEG 编码器填充 CameraFrame::jpeg。
bool EncodePpm(const CameraFrame& frame, std::string* output);

// 将 RGB 帧写入 PPM（P6）文件，主要用于板级联调和诊断。正式程序不会调用此辅助函数。
bool WritePpm(const std::string& path, const CameraFrame& frame);

}  // namespace hal
}  // namespace zhi

#endif  // ZHI_EYE_HAL_CAMERA_H
