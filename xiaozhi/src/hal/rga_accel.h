#ifndef ZHI_EYE_HAL_RGA_ACCEL_H
#define ZHI_EYE_HAL_RGA_ACCEL_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace zhi {
namespace hal {

enum class RgaYuvFormat {
    kYuyv,
    kUyvy,
    kNv12,
    kNv21,
};

// Convert packed YUV or single-plane semi-planar YUV frames to RGB888.
// Imported RGA handles are retained while the camera is open, which avoids
// rebuilding the RGA driver's address mappings for every captured frame.
class RgaYuvConverter {
public:
    RgaYuvConverter();
    ~RgaYuvConverter();

    RgaYuvConverter(const RgaYuvConverter&) = delete;
    RgaYuvConverter& operator=(const RgaYuvConverter&) = delete;

    // Returns false when RGA is unavailable or rejects the buffer; callers
    // should keep their CPU conversion as the compatibility fallback.
    bool Convert(const uint8_t* source, size_t source_size, int width, int height,
                 unsigned int stride, RgaYuvFormat format, std::vector<uint8_t>* rgb);

    // Must be called before the memory passed to Convert() is unmapped.
    void Reset();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace hal
}  // namespace zhi

#endif  // ZHI_EYE_HAL_RGA_ACCEL_H
