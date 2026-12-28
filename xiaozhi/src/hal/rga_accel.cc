#include "hal/rga_accel.h"

#include <algorithm>
#include <climits>
#include <cstring>
#include <limits>
#include <utility>

#include "hal/hal_log.h"

#ifndef ZHI_EYE_ENABLE_RGA
#define ZHI_EYE_ENABLE_RGA 0
#endif

#if ZHI_EYE_ENABLE_RGA
#include <im2d.h>
#include <rga.h>
#endif

#define TAG "rga"

namespace zhi {
namespace hal {

namespace {

#if ZHI_EYE_ENABLE_RGA
bool ValidFrame(int width, int height, unsigned int stride, size_t source_size,
                RgaYuvFormat format) {
    if (width <= 0 || height <= 0 || (width & 1) != 0 || (height & 1) != 0 ||
        stride < static_cast<unsigned int>(width)) {
        return false;
    }
    const size_t rows = static_cast<size_t>(height);
    if (rows > std::numeric_limits<size_t>::max() / stride) return false;
    const size_t luma_size = rows * stride;
    size_t required = luma_size;
    if (format == RgaYuvFormat::kYuyv || format == RgaYuvFormat::kUyvy) {
        if ((stride & 1u) != 0) return false;
        if (stride < static_cast<unsigned int>(width) * 2u) return false;
    } else {
        const size_t chroma_rows = rows / 2;
        if (chroma_rows > std::numeric_limits<size_t>::max() / stride) return false;
        required += chroma_rows * stride;
    }
    return required <= source_size;
}
#endif

#if ZHI_EYE_ENABLE_RGA
int RgaFormat(RgaYuvFormat format) {
    switch (format) {
        case RgaYuvFormat::kYuyv:
            return RK_FORMAT_YUYV_422;
        case RgaYuvFormat::kUyvy:
            return RK_FORMAT_UYVY_422;
        case RgaYuvFormat::kNv12:
            return RK_FORMAT_YCbCr_420_SP;
        case RgaYuvFormat::kNv21:
            return RK_FORMAT_YCrCb_420_SP;
    }
    return 0;
}

int RgaWidthStride(unsigned int byte_stride, RgaYuvFormat format) {
    if (format == RgaYuvFormat::kYuyv || format == RgaYuvFormat::kUyvy) {
        return static_cast<int>(byte_stride / 2u);
    }
    return static_cast<int>(byte_stride);
}
#endif

}  // namespace

struct RgaYuvConverter::Impl {
#if ZHI_EYE_ENABLE_RGA
    struct SourceBuffer {
        const uint8_t* address = nullptr;
        size_t size = 0;
        rga_buffer_handle_t handle = 0;
    };

    void Disable(const char* reason) {
        if (!disabled) {
            disabled = true;
            ZI_LOGW(TAG, "RGA 摄像头颜色转换不可用，回退 CPU：%s", reason);
        }
    }

    rga_buffer_handle_t FindOrImportSource(const uint8_t* source, size_t source_size) {
        for (const SourceBuffer& candidate : source_buffers) {
            if (candidate.address == source && candidate.size == source_size) {
                return candidate.handle;
            }
        }

        const rga_buffer_handle_t handle =
            importbuffer_virtualaddr(const_cast<uint8_t*>(source),
                                     static_cast<int>(source_size));
        if (handle == 0) return 0;

        // V4L2 MMAP normally has four rotating buffers. Keep a small bounded
        // cache for those addresses while avoiding unbounded driver mappings.
        if (source_buffers.size() >= 8) {
            if (source_buffers.front().handle != 0) {
                releasebuffer_handle(source_buffers.front().handle);
            }
            source_buffers.erase(source_buffers.begin());
        }
        source_buffers.push_back(SourceBuffer{source, source_size, handle});
        return handle;
    }

    bool EnsureOutput(size_t output_size) {
        if (output_handle != 0 && output.size() == output_size) return true;

        if (output_handle != 0) {
            releasebuffer_handle(output_handle);
            output_handle = 0;
        }
        try {
            output.resize(output_size);
        } catch (...) {
            output.clear();
            return false;
        }
        output_handle = importbuffer_virtualaddr(output.data(), static_cast<int>(output_size));
        if (output_handle == 0) {
            output.clear();
            return false;
        }
        return true;
    }

    bool disabled = false;
    std::vector<SourceBuffer> source_buffers;
    std::vector<uint8_t> output;
    rga_buffer_handle_t output_handle = 0;
#endif

    void Reset() {
#if ZHI_EYE_ENABLE_RGA
        if (output_handle != 0) {
            releasebuffer_handle(output_handle);
            output_handle = 0;
        }
        for (const SourceBuffer& source : source_buffers) {
            if (source.handle != 0) releasebuffer_handle(source.handle);
        }
        source_buffers.clear();
        output.clear();
        disabled = false;
#endif
    }
};

RgaYuvConverter::RgaYuvConverter() : impl_(std::make_unique<Impl>()) {}

RgaYuvConverter::~RgaYuvConverter() = default;

void RgaYuvConverter::Reset() {
    if (!impl_) return;
#if ZHI_EYE_ENABLE_RGA
    impl_->Reset();
#endif
}

bool RgaYuvConverter::Convert(const uint8_t* source, size_t source_size, int width, int height,
                              unsigned int stride, RgaYuvFormat format,
                              std::vector<uint8_t>* rgb) {
#if !ZHI_EYE_ENABLE_RGA
    (void)source;
    (void)source_size;
    (void)width;
    (void)height;
    (void)stride;
    (void)format;
    (void)rgb;
    return false;
#else
    if (!impl_ || impl_->disabled || !rgb ||
        !ValidFrame(width, height, stride, source_size, format)) {
        return false;
    }

    const size_t packed_row = static_cast<size_t>(width) * 3;
    if (packed_row > std::numeric_limits<size_t>::max() / static_cast<size_t>(height)) {
        return false;
    }
    const size_t output_size = packed_row * static_cast<size_t>(height);
    if (source_size > static_cast<size_t>(INT_MAX) ||
        output_size > static_cast<size_t>(INT_MAX)) {
        return false;
    }

    const rga_buffer_handle_t source_handle =
        impl_->FindOrImportSource(source, source_size);
    if (source_handle == 0 || !impl_->EnsureOutput(output_size)) {
        impl_->Disable("importbuffer_virtualaddr 失败");
        return false;
    }

    const int source_format = RgaFormat(format);
    rga_buffer_t source_image =
        wrapbuffer_handle(source_handle, width, height, source_format,
                          RgaWidthStride(stride, format), height);
    rga_buffer_t output_image =
        wrapbuffer_handle(impl_->output_handle, width, height, RK_FORMAT_RGB_888, width, height);
    rga_buffer_t pattern{};
    im_rect source_rect{};
    im_rect output_rect{};
    im_rect pattern_rect{};
    IM_STATUS status = imcheck_t(source_image, output_image, pattern, source_rect, output_rect,
                                 pattern_rect, 0);
    if (status == IM_STATUS_NOERROR) {
        status = imcvtcolor_t(source_image, output_image, source_format, RK_FORMAT_RGB_888,
                              IM_YUV_TO_RGB_BT601_LIMIT, 1);
    }

    if (status != IM_STATUS_SUCCESS) {
        impl_->Disable(imStrError_t(status));
        return false;
    }

    rgb->assign(impl_->output.begin(), impl_->output.end());
    return true;
#endif
}

}  // namespace hal
}  // namespace zhi
