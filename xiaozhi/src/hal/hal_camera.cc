#include "hal/hal_camera.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

#include "config/app_config.h"
#include "hal/hal_log.h"
#include "hal/rga_accel.h"

#ifndef CAMERA_ENABLE
#define CAMERA_ENABLE 1
#endif
#ifndef CAMERA_V4L2_CAPTURE_SKIP_FRAMES
#define CAMERA_V4L2_CAPTURE_SKIP_FRAMES 3
#endif

#include <linux/videodev2.h>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#define TAG "cam"

namespace zhi {
namespace hal {

namespace {

constexpr int kCapturePollTimeoutMs = 2000;
constexpr int kMinCameraDimension = 16;
constexpr int kMaxCameraDimension = 8192;
constexpr int kMaxCaptureSkipFrames = 30;
constexpr size_t kMaxFrameBytes = 16u * 1024u * 1024u;

bool ValidDimensions(int width, int height) {
    if (width < kMinCameraDimension || height < kMinCameraDimension ||
        width > kMaxCameraDimension || height > kMaxCameraDimension ||
        (width & 1) != 0 || (height & 1) != 0) {
        return false;
    }
    const size_t width_size = static_cast<size_t>(width);
    const size_t height_size = static_cast<size_t>(height);
    if (width_size > std::numeric_limits<size_t>::max() / height_size) return false;
    const size_t pixels = width_size * height_size;
    return pixels <= std::numeric_limits<size_t>::max() / 3;
}

bool FitsRgbFrame(int width, int height) {
    if (!ValidDimensions(width, height)) return false;
    const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
    return pixels * 3 <= kMaxFrameBytes;
}

#if defined(__ARM_NEON)
struct NeonRgb8 {
    uint8x8_t r;
    uint8x8_t g;
    uint8x8_t b;
};

struct NeonI32x4Pair {
    int32x4_t low;
    int32x4_t high;
};

NeonI32x4Pair ExpandNeon(int16x8_t value) {
    return {vmovl_s16(vget_low_s16(value)), vmovl_s16(vget_high_s16(value))};
}

NeonI32x4Pair NeonChannel(int16x8_t luma, int16x8_t first_chroma,
                           int16x8_t second_chroma, int luma_coeff,
                           int first_coeff, int second_coeff) {
    const NeonI32x4Pair luma32 = ExpandNeon(luma);
    const NeonI32x4Pair first32 = ExpandNeon(first_chroma);
    const NeonI32x4Pair second32 = ExpandNeon(second_chroma);
    return {
        vaddq_s32(vaddq_s32(vmulq_n_s32(luma32.low, luma_coeff),
                            vmulq_n_s32(first32.low, first_coeff)),
                  vmulq_n_s32(second32.low, second_coeff)),
        vaddq_s32(vaddq_s32(vmulq_n_s32(luma32.high, luma_coeff),
                            vmulq_n_s32(first32.high, first_coeff)),
                  vmulq_n_s32(second32.high, second_coeff)),
    };
}

uint8x8_t NarrowNeon(NeonI32x4Pair value) {
    const int32x4_t rounding = vdupq_n_s32(128);
    value.low = vshrq_n_s32(vaddq_s32(value.low, rounding), 8);
    value.high = vshrq_n_s32(vaddq_s32(value.high, rounding), 8);
    return vqmovn_u16(vcombine_u16(vqmovun_s32(value.low), vqmovun_s32(value.high)));
}

NeonRgb8 NeonYuvToRgb8(uint8x8_t y, uint8x8_t u, uint8x8_t v) {
    const int16x8_t luma = vmaxq_s16(
        vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(y)), vdupq_n_s16(16)),
        vdupq_n_s16(0));
    const int16x8_t u_delta = vsubq_s16(
        vreinterpretq_s16_u16(vmovl_u8(u)), vdupq_n_s16(128));
    const int16x8_t v_delta = vsubq_s16(
        vreinterpretq_s16_u16(vmovl_u8(v)), vdupq_n_s16(128));
    return {
        NarrowNeon(NeonChannel(luma, v_delta, u_delta, 298, 409, 0)),
        NarrowNeon(NeonChannel(luma, u_delta, v_delta, 298, -100, -208)),
        NarrowNeon(NeonChannel(luma, u_delta, v_delta, 298, 516, 0)),
    };
}

void StoreNeonRgb8(uint8_t* destination, uint8x8_t r, uint8x8_t g, uint8x8_t b) {
    uint8x8x3_t rgb = {{r, g, b}};
    vst3_u8(destination, rgb);
}

void StoreNeonRgb16(uint8_t* destination, const NeonRgb8& even, const NeonRgb8& odd) {
    const uint8x8x2_t r = vzip_u8(even.r, odd.r);
    const uint8x8x2_t g = vzip_u8(even.g, odd.g);
    const uint8x8x2_t b = vzip_u8(even.b, odd.b);
    StoreNeonRgb8(destination, r.val[0], g.val[0], b.val[0]);
    StoreNeonRgb8(destination + 24, r.val[1], g.val[1], b.val[1]);
}
#endif

int ConfiguredCameraInt(const char* name, int fallback, int minimum, int maximum) {
    const char* configured = std::getenv(name);
    if (!configured || !*configured) return fallback;

    errno = 0;
    char* end = nullptr;
    const long parsed = std::strtol(configured, &end, 10);
    if (errno == ERANGE || end == configured || *end != '\0' || parsed < minimum ||
        parsed > maximum) {
        ZI_LOGW(TAG, "摄像头参数无效：%s=%s，使用默认值 %d", name, configured, fallback);
        return fallback;
    }
    return static_cast<int>(parsed);
}

int CaptureSkipFrames() {
    return ConfiguredCameraInt("XIAOZHI_CAMERA_CAPTURE_SKIP_FRAMES",
                               CAMERA_V4L2_CAPTURE_SKIP_FRAMES, 0,
                               kMaxCaptureSkipFrames);
}

std::string PixelFormatLabel(__u32 format) {
    switch (format) {
        case V4L2_PIX_FMT_MJPEG: return "MJPG";
        case V4L2_PIX_FMT_JPEG: return "JPEG";
        case V4L2_PIX_FMT_NV12: return "NV12";
        case V4L2_PIX_FMT_NV21: return "NV21";
        case V4L2_PIX_FMT_NV12M: return "NV12M";
        case V4L2_PIX_FMT_NV21M: return "NV21M";
        case V4L2_PIX_FMT_YUYV: return "YUYV";
        case V4L2_PIX_FMT_UYVY: return "UYVY";
        default: return "unknown";
    }
}

__u32 PixelFormatFromLabel(const std::string& label) {
    if (label == "MJPG" || label == "MJPEG") return V4L2_PIX_FMT_MJPEG;
    if (label == "JPEG") return V4L2_PIX_FMT_JPEG;
    if (label == "NV12") return V4L2_PIX_FMT_NV12;
    if (label == "NV21") return V4L2_PIX_FMT_NV21;
    if (label == "NV12M") return V4L2_PIX_FMT_NV12M;
    if (label == "NV21M") return V4L2_PIX_FMT_NV21M;
    if (label == "YUYV") return V4L2_PIX_FMT_YUYV;
    if (label == "UYVY") return V4L2_PIX_FMT_UYVY;
    return 0;
}

bool SupportedPixelFormat(__u32 format) {
    return format == V4L2_PIX_FMT_MJPEG || format == V4L2_PIX_FMT_JPEG ||
           format == V4L2_PIX_FMT_NV12 || format == V4L2_PIX_FMT_NV21 ||
           format == V4L2_PIX_FMT_NV12M || format == V4L2_PIX_FMT_NV21M ||
           format == V4L2_PIX_FMT_YUYV || format == V4L2_PIX_FMT_UYVY;
}

void AppendCameraMode(std::vector<CameraMode>* modes, const std::string& device,
                      const std::string& format, int width, int height) {
    if (!modes || format.empty() || !ValidDimensions(width, height)) return;
    const CameraMode candidate{device, format, width, height};
    for (const auto& existing : *modes) {
        if (existing.device == candidate.device && existing.format == candidate.format &&
            existing.width == candidate.width && existing.height == candidate.height) {
            return;
        }
    }
    modes->push_back(candidate);
}

// ---------- V4L2 MMAP 后端 ----------
class V4l2CameraDevice final : public CameraDevice {
    struct MappedPlane {
        uint8_t* data = nullptr;
        size_t length = 0;
        off_t offset = 0;
    };

    struct MappedBuffer {
        std::array<MappedPlane, VIDEO_MAX_PLANES> planes = {};
        uint32_t plane_count = 0;
    };

public:
    ~V4l2CameraDevice() override { Close(); }

    bool Open(const CameraMode& mode) override {
        const std::string& device = mode.device;
        if (device.empty() || !ValidDimensions(mode.width, mode.height)) {
            ZI_LOGE(TAG, "摄像头模式无效：%s %s %dx%d", device.c_str(), mode.format.c_str(),
                    mode.width, mode.height);
            return false;
        }
        const __u32 requested_format = PixelFormatFromLabel(mode.format);
        if (requested_format == 0) {
            ZI_LOGE(TAG, "不支持的摄像头格式：%s", mode.format.c_str());
            return false;
        }

        // O_NONBLOCK 让失效或断开的摄像头可以通过 poll 超时返回，避免 MCP
        // 工作线程永久阻塞在 DQBUF。
        fd_ = ::open(device.c_str(), O_RDWR | O_NONBLOCK);
        if (fd_ < 0) {
            ZI_LOGW(TAG, "打开 %s 失败：%s", device.c_str(), strerror(errno));
            return false;
        }

        struct v4l2_capability cap = {};
        if (ioctl(fd_, VIDIOC_QUERYCAP, &cap) < 0) {
            ZI_LOGE(TAG, "VIDIOC_QUERYCAP 对 %s 失败：%s", device.c_str(), strerror(errno));
            Close();
            return false;
        }
        const __u32 capabilities = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                                       ? cap.device_caps
                                       : cap.capabilities;
        if (!(capabilities & V4L2_CAP_STREAMING) ||
            !(capabilities & (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_VIDEO_CAPTURE_MPLANE))) {
            ZI_LOGE(TAG, "%s 不是流式 V4L2 采集设备", device.c_str());
            Close();
            return false;
        }

        bool format_ok = false;
        if ((capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE) &&
            TrySetFormat(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, requested_format,
                         mode.width, mode.height)) {
            format_ok = true;
        }
        if (!format_ok && (capabilities & V4L2_CAP_VIDEO_CAPTURE) &&
            TrySetFormat(V4L2_BUF_TYPE_VIDEO_CAPTURE, requested_format,
                         mode.width, mode.height)) {
            format_ok = true;
        }
        if (!format_ok || width_ != mode.width || height_ != mode.height) {
            ZI_LOGE(TAG, "VIDIOC_S_FMT 对 %s 设置 %s %dx%d 失败或尺寸被驱动改写为 %dx%d",
                    device.c_str(), mode.format.c_str(), mode.width, mode.height,
                    width_, height_);
            Close();
            return false;
        }
        ZI_LOGI(TAG, "V4L2 已打开 %s：%dx%d（类型=%s 格式=%s 行跨度=%u 平面=%u）",
                device.c_str(), width_, height_,
                buffer_type_ == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE ? "多平面" : "单平面",
                PixelFormatName(pixel_format_), strides_[0], plane_count_);

        struct v4l2_requestbuffers req = {};
        req.count = 4;
        req.type = buffer_type_;
        req.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd_, VIDIOC_REQBUFS, &req) < 0 || req.count < 2) {
            ZI_LOGE(TAG, "VIDIOC_REQBUFS 失败或返回的缓冲区数量过少");
            Close();
            return false;
        }
        bufs_.resize(req.count);
        for (uint32_t i = 0; i < req.count; ++i) {
            struct v4l2_buffer buf = {};
            buf.type = buffer_type_;
            buf.memory = V4L2_MEMORY_MMAP;
            buf.index = i;
            std::array<v4l2_plane, VIDEO_MAX_PLANES> planes = {};
            if (buffer_type_ == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
                buf.m.planes = planes.data();
                buf.length = VIDEO_MAX_PLANES;
            }
            if (ioctl(fd_, VIDIOC_QUERYBUF, &buf) < 0) {
                ZI_LOGE(TAG, "VIDIOC_QUERYBUF %u 失败", i);
                Close();
                return false;
            }
            if (buffer_type_ == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
                const uint32_t count = std::min<uint32_t>(buf.length, plane_count_);
                if (count == 0) {
                    ZI_LOGE(TAG, "VIDIOC_QUERYBUF %u 返回了空平面", i);
                    Close();
                    return false;
                }
                bufs_[i].plane_count = count;
                for (uint32_t plane = 0; plane < count; ++plane) {
                    if (!MapPlane(&bufs_[i].planes[plane], planes[plane].length,
                                  planes[plane].m.mem_offset)) {
                        ZI_LOGE(TAG, "mmap 缓冲区 %u 平面 %u 失败：%s", i, plane,
                                strerror(errno));
                        Close();
                        return false;
                    }
                }
            } else {
                if (buf.length == 0 ||
                    !MapPlane(&bufs_[i].planes[0], buf.length, buf.m.offset)) {
                    ZI_LOGE(TAG, "mmap 缓冲区 %u 失败：%s", i, strerror(errno));
                    Close();
                    return false;
                }
                bufs_[i].plane_count = 1;
            }
        }

        for (uint32_t i = 0; i < req.count; ++i) {
            if (!QueueBuffer(i)) {
                ZI_LOGE(TAG, "VIDIOC_QBUF %u 失败", i);
                Close();
                return false;
            }
        }

        enum v4l2_buf_type type = buffer_type_;
        if (ioctl(fd_, VIDIOC_STREAMON, &type) < 0) {
            ZI_LOGE(TAG, "VIDIOC_STREAMON 对 %s 启动失败：%s", device.c_str(),
                    strerror(errno));
            Close();
            return false;
        }
        streaming_ = true;
        first_capture_ = true;
        return true;
    }

    bool CaptureFrame(CameraFrame* frame) override {
        if (!frame || fd_ < 0 || !streaming_) return false;
        frame->rgb.clear();
        frame->jpeg.clear();
        frame->encoded_mime.clear();

        // 摄像头保持打开时，驱动队列里可能积压上一次拍照后立即完成的旧帧。
        // 先清空所有已完成缓冲，再等待新帧，保证工具调用拿到的是当前画面。
        if (!DrainCompletedBuffers()) return false;

        const int skip_frames = first_capture_ ? CaptureSkipFrames() : 0;
        for (int index = 0; index < skip_frames; ++index) {
            struct v4l2_buffer discarded = {};
            std::array<v4l2_plane, VIDEO_MAX_PLANES> discarded_planes = {};
            if (!DequeueBuffer(&discarded, &discarded_planes, true)) return false;
            if (!QueueBuffer(discarded.index)) {
                ZI_LOGW(TAG, "重新排队预热帧失败：%s", strerror(errno));
                return false;
            }
        }
        first_capture_ = false;

        struct v4l2_buffer buf = {};
        std::array<v4l2_plane, VIDEO_MAX_PLANES> planes = {};
        if (!DequeueBuffer(&buf, &planes, true)) return false;

        bool ok = !(buf.flags & V4L2_BUF_FLAG_ERROR) && buf.index < bufs_.size() &&
                  bufs_[buf.index].plane_count > 0;
        if (ok && buffer_type_ == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE &&
            buf.length < bufs_[buf.index].plane_count) {
            ok = false;
        }
        const size_t bytes_used =
            ok ? static_cast<size_t>(buffer_type_ == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
                                         ? planes[0].bytesused
                                         : buf.bytesused)
                : 0;
        const uint8_t* data = ok ? bufs_[buf.index].planes[0].data : nullptr;
        const size_t mapped_length =
            ok ? bufs_[buf.index].planes[0].length : 0;
        ok = ok && data != nullptr && mapped_length > 0 && bytes_used > 0 &&
             bytes_used <= mapped_length && bytes_used <= kMaxFrameBytes;

        if (ok && (pixel_format_ == V4L2_PIX_FMT_MJPEG ||
                   pixel_format_ == V4L2_PIX_FMT_JPEG)) {
            const size_t jpeg_size = JpegPayloadSize(data, bytes_used);
            ok = jpeg_size > 0;
            if (ok) {
                frame->width = width_;
                frame->height = height_;
                frame->jpeg.assign(data, data + jpeg_size);
                frame->encoded_mime = "image/jpeg";
            } else {
                ZI_LOGW(TAG, "摄像头返回的 MJPEG 帧缺少有效 JPEG 起止标记");
            }
        } else if (ok && (pixel_format_ == V4L2_PIX_FMT_YUYV ||
                          pixel_format_ == V4L2_PIX_FMT_UYVY)) {
            const auto rga_format = pixel_format_ == V4L2_PIX_FMT_UYVY
                                        ? RgaYuvFormat::kUyvy
                                        : RgaYuvFormat::kYuyv;
            ok = rga_converter_.Convert(data, bytes_used, width_, height_, strides_[0],
                                        rga_format, &frame->rgb);
            if (!ok) {
                ok = YuyvToRgb(data, bytes_used, frame->rgb, width_, height_, strides_[0],
                               pixel_format_ == V4L2_PIX_FMT_UYVY);
            }
            if (ok) {
                frame->width = width_;
                frame->height = height_;
            }
        } else if (ok && IsNv12Format(pixel_format_)) {
            const uint8_t* uv = nullptr;
            size_t uv_length = 0;
            unsigned int uv_stride = strides_[0];
            if (bufs_[buf.index].plane_count >= 2) {
                const size_t uv_bytes_used = static_cast<size_t>(planes[1].bytesused);
                uv = bufs_[buf.index].planes[1].data;
                uv_length = uv_bytes_used > 0 ? uv_bytes_used
                                              : bufs_[buf.index].planes[1].length;
                uv_stride = strides_[1] > 0 ? strides_[1] : strides_[0];
            } else {
                const size_t chroma_offset =
                    static_cast<size_t>(height_) * static_cast<size_t>(strides_[0]);
                if (chroma_offset <= bytes_used &&
                    bytes_used - chroma_offset <= mapped_length - chroma_offset) {
                    uv = data + chroma_offset;
                    uv_length = bytes_used - chroma_offset;
                } else {
                    ok = false;
                }
            }
            if (ok) {
                const bool nv21 = pixel_format_ == V4L2_PIX_FMT_NV21 ||
                                  pixel_format_ == V4L2_PIX_FMT_NV21M;
                if (bufs_[buf.index].plane_count == 1) {
                    ok = rga_converter_.Convert(
                        data, bytes_used, width_, height_, strides_[0],
                        nv21 ? RgaYuvFormat::kNv21 : RgaYuvFormat::kNv12, &frame->rgb);
                } else {
                    ok = false;
                }
                if (!ok) {
                    ok = Nv12ToRgb(data, bytes_used, uv, uv_length, frame->rgb, width_, height_,
                                   strides_[0], uv_stride, nv21);
                }
                if (ok) {
                    frame->width = width_;
                    frame->height = height_;
                }
            }
        }

        if (!QueueBuffer(buf.index)) {
            ZI_LOGW(TAG, "VIDIOC_QBUF 失败：%s", strerror(errno));
            ok = false;
        }
        if (!ok) {
            frame->rgb.clear();
            frame->jpeg.clear();
            frame->encoded_mime.clear();
            frame->width = 0;
            frame->height = 0;
        }
        return ok;
    }

    void Close() override {
        rga_converter_.Reset();
        if (fd_ >= 0 && streaming_) {
            enum v4l2_buf_type type = buffer_type_;
            ioctl(fd_, VIDIOC_STREAMOFF, &type);
        }
        for (auto& buffer : bufs_) {
            for (auto& plane : buffer.planes) {
                if (plane.data != nullptr && plane.length != 0) {
                    munmap(plane.data, plane.length);
                }
                plane.data = nullptr;
                plane.length = 0;
                plane.offset = 0;
            }
            buffer.plane_count = 0;
        }
        bufs_.clear();
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        width_ = 0;
        height_ = 0;
        strides_.fill(0);
        pixel_format_ = 0;
        plane_count_ = 0;
        buffer_type_ = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        streaming_ = false;
        first_capture_ = true;
    }

private:
    static const char* PixelFormatName(__u32 format) {
        if (format == V4L2_PIX_FMT_MJPEG) return "MJPEG";
        if (format == V4L2_PIX_FMT_JPEG) return "JPEG";
        if (format == V4L2_PIX_FMT_NV12) return "NV12";
        if (format == V4L2_PIX_FMT_NV21) return "NV21";
        if (format == V4L2_PIX_FMT_NV12M) return "NV12M";
        if (format == V4L2_PIX_FMT_NV21M) return "NV21M";
        if (format == V4L2_PIX_FMT_YUYV) return "YUYV";
        if (format == V4L2_PIX_FMT_UYVY) return "UYVY";
        return "unknown";
    }

    static bool IsSupportedFormat(__u32 format) {
        return format == V4L2_PIX_FMT_MJPEG || format == V4L2_PIX_FMT_JPEG ||
               format == V4L2_PIX_FMT_NV12 || format == V4L2_PIX_FMT_NV21 ||
               format == V4L2_PIX_FMT_NV12M || format == V4L2_PIX_FMT_NV21M ||
               format == V4L2_PIX_FMT_YUYV || format == V4L2_PIX_FMT_UYVY;
    }

    static bool IsNv12Format(__u32 format) {
        return format == V4L2_PIX_FMT_NV12 || format == V4L2_PIX_FMT_NV21 ||
               format == V4L2_PIX_FMT_NV12M || format == V4L2_PIX_FMT_NV21M;
    }

    static size_t JpegPayloadSize(const uint8_t* data, size_t length) {
        if (!data || length < 4 || data[0] != 0xff || data[1] != 0xd8) return 0;
        // 部分 UVC 驱动把 bytesused 报为固定缓冲长度，并在 EOI 后补零。
        // 从尾部定位最后一个 EOI，只上传实际 JPEG 数据。
        for (size_t end = length; end >= 4; --end) {
            if (data[end - 2] == 0xff && data[end - 1] == 0xd9) return end;
        }
        return 0;
    }

    bool TrySetFormat(enum v4l2_buf_type type, __u32 requested, int width, int height) {
        struct v4l2_format fmt = {};
        fmt.type = type;
        if (type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            fmt.fmt.pix_mp.width = static_cast<__u32>(width);
            fmt.fmt.pix_mp.height = static_cast<__u32>(height);
            fmt.fmt.pix_mp.pixelformat = requested;
            fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
            fmt.fmt.pix_mp.num_planes = 1;
        } else {
            fmt.fmt.pix.width = static_cast<__u32>(width);
            fmt.fmt.pix.height = static_cast<__u32>(height);
            fmt.fmt.pix.pixelformat = requested;
            fmt.fmt.pix.field = V4L2_FIELD_NONE;
        }
        if (ioctl(fd_, VIDIOC_S_FMT, &fmt) < 0) return false;

        __u32 actual_format = 0;
        if (type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            actual_format = fmt.fmt.pix_mp.pixelformat;
            if (fmt.fmt.pix_mp.num_planes == 0 ||
                fmt.fmt.pix_mp.num_planes > VIDEO_MAX_PLANES) {
                return false;
            }
            width_ = static_cast<int>(fmt.fmt.pix_mp.width);
            height_ = static_cast<int>(fmt.fmt.pix_mp.height);
            plane_count_ = fmt.fmt.pix_mp.num_planes;
            strides_.fill(0);
            for (uint32_t plane = 0; plane < plane_count_; ++plane) {
                strides_[plane] = fmt.fmt.pix_mp.plane_fmt[plane].bytesperline;
            }
        } else {
            actual_format = fmt.fmt.pix.pixelformat;
            width_ = static_cast<int>(fmt.fmt.pix.width);
            height_ = static_cast<int>(fmt.fmt.pix.height);
            plane_count_ = 1;
            strides_.fill(0);
            strides_[0] = fmt.fmt.pix.bytesperline;
        }
        if (!IsSupportedFormat(actual_format) || !ValidDimensions(width_, height_)) return false;
        pixel_format_ = actual_format;
        buffer_type_ = type;
        if (strides_[0] == 0) strides_[0] = static_cast<unsigned int>(width_);
        if (pixel_format_ == V4L2_PIX_FMT_YUYV || pixel_format_ == V4L2_PIX_FMT_UYVY) {
            strides_[0] = std::max(strides_[0], static_cast<unsigned int>(width_) * 2);
        }
        if (IsNv12Format(pixel_format_)) {
            for (uint32_t plane = 1; plane < plane_count_; ++plane) {
                if (strides_[plane] == 0) strides_[plane] = strides_[0];
            }
        }
        if (!(pixel_format_ == V4L2_PIX_FMT_MJPEG || pixel_format_ == V4L2_PIX_FMT_JPEG) &&
            !FitsRgbFrame(width_, height_)) {
            return false;
        }
        return true;
    }

    bool MapPlane(MappedPlane* plane, size_t length, off_t offset) {
        if (!plane || length == 0) return false;
        void* mapped = mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, offset);
        if (mapped == MAP_FAILED) return false;
        plane->data = static_cast<uint8_t*>(mapped);
        plane->length = length;
        plane->offset = offset;
        return true;
    }

    bool DequeueBuffer(v4l2_buffer* buf,
                       std::array<v4l2_plane, VIDEO_MAX_PLANES>* planes,
                       bool wait_for_frame) {
        if (!buf || !planes) return false;
        if (wait_for_frame) {
            struct pollfd pfd = {fd_, POLLIN | POLLPRI, 0};
            int poll_result;
            do {
                poll_result = poll(&pfd, 1, kCapturePollTimeoutMs);
            } while (poll_result < 0 && errno == EINTR);
            if (poll_result == 0) {
                ZI_LOGW(TAG, "摄像头帧读取超时（%d ms）", kCapturePollTimeoutMs);
                return false;
            }
            if (poll_result < 0) {
                ZI_LOGW(TAG, "摄像头 poll 失败：%s", strerror(errno));
                return false;
            }
            if (!(pfd.revents & (POLLIN | POLLPRI)) ||
                (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                ZI_LOGW(TAG, "摄像头 poll 返回异常事件：0x%x", pfd.revents);
                return false;
            }
        }

        *buf = {};
        buf->type = buffer_type_;
        buf->memory = V4L2_MEMORY_MMAP;
        planes->fill(v4l2_plane{});
        if (buffer_type_ == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            buf->m.planes = planes->data();
            buf->length = VIDEO_MAX_PLANES;
        }
        int result;
        do {
            result = ioctl(fd_, VIDIOC_DQBUF, buf);
        } while (result < 0 && errno == EINTR);
        if (result < 0 && (wait_for_frame || errno != EAGAIN)) {
            ZI_LOGW(TAG, "VIDIOC_DQBUF 失败：%s", strerror(errno));
        }
        return result == 0;
    }

    bool DrainCompletedBuffers() {
        for (size_t count = 0; count < bufs_.size(); ++count) {
            struct v4l2_buffer buf = {};
            std::array<v4l2_plane, VIDEO_MAX_PLANES> planes = {};
            if (!DequeueBuffer(&buf, &planes, false)) {
                return errno == EAGAIN;
            }
            if (!QueueBuffer(buf.index)) {
                ZI_LOGW(TAG, "重新排队旧帧失败：%s", strerror(errno));
                return false;
            }
        }
        return true;
    }

    bool QueueBuffer(uint32_t index) {
        if (index >= bufs_.size()) return false;
        struct v4l2_buffer buf = {};
        buf.type = buffer_type_;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = index;
        std::array<v4l2_plane, VIDEO_MAX_PLANES> planes = {};
        if (buffer_type_ == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            const uint32_t count = bufs_[index].plane_count;
            buf.m.planes = planes.data();
            buf.length = count;
            for (uint32_t plane = 0; plane < count; ++plane) {
                planes[plane].length =
                    static_cast<__u32>(bufs_[index].planes[plane].length);
                planes[plane].m.mem_offset =
                    static_cast<__u32>(bufs_[index].planes[plane].offset);
            }
        }
        int result;
        do {
            result = ioctl(fd_, VIDIOC_QBUF, &buf);
        } while (result < 0 && errno == EINTR);
        return result == 0;
    }

    static uint8_t Clamp(int value) {
        return static_cast<uint8_t>(std::max(0, std::min(255, value)));
    }

    static void YuvToRgb(int y, int u, int v, uint8_t* output) {
        const int c = std::max(0, y - 16);
        output[0] = Clamp((298 * c + 409 * (v - 128) + 128) >> 8);
        output[1] = Clamp((298 * c - 100 * (u - 128) - 208 * (v - 128) + 128) >> 8);
        output[2] = Clamp((298 * c + 516 * (u - 128) + 128) >> 8);
    }

    static bool YuyvToRgb(const uint8_t* yuyv, size_t length, std::vector<uint8_t>& rgb,
                          int width, int height, unsigned int stride, bool uyvy) {
        if (!yuyv || !FitsRgbFrame(width, height) ||
            stride < static_cast<unsigned>(width * 2) ||
            static_cast<size_t>(height) > length / stride) {
            return false;
        }
        rgb.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 3);
        for (int y = 0; y < height; ++y) {
            const size_t row_offset = static_cast<size_t>(y) * stride;
            if (row_offset + static_cast<size_t>(width) * 2 > length) return false;
            const uint8_t* row = yuyv + row_offset;
#if defined(__ARM_NEON)
            int x = 0;
            for (; x + 16 <= width; x += 16) {
                const uint8x8x4_t packed = vld4_u8(row + static_cast<size_t>(x) * 2);
                const uint8x8_t y_even = uyvy ? packed.val[1] : packed.val[0];
                const uint8x8_t chroma_u = uyvy ? packed.val[0] : packed.val[1];
                const uint8x8_t y_odd = uyvy ? packed.val[3] : packed.val[2];
                const uint8x8_t chroma_v = uyvy ? packed.val[2] : packed.val[3];
                const NeonRgb8 even = NeonYuvToRgb8(y_even, chroma_u, chroma_v);
                const NeonRgb8 odd = NeonYuvToRgb8(y_odd, chroma_u, chroma_v);
                StoreNeonRgb16(rgb.data() +
                                   (static_cast<size_t>(y) * static_cast<size_t>(width) + x) * 3,
                               even, odd);
            }
            for (; x < width; x += 2) {
#else
            for (int x = 0; x < width; x += 2) {
#endif
                const size_t offset = static_cast<size_t>(x) * 2;
                if (offset + 4 > static_cast<size_t>(width) * 2) return false;
                const uint8_t* p = row + offset;
                const int y0 = uyvy ? p[1] : p[0];
                const int u = uyvy ? p[0] : p[1];
                const int y1 = uyvy ? p[3] : p[2];
                const int v = uyvy ? p[2] : p[3];
                for (int k = 0; k < 2 && x + k < width; ++k) {
                    const int yy = (k == 0) ? y0 : y1;
                    const size_t out = (static_cast<size_t>(y) * static_cast<size_t>(width) +
                                        static_cast<size_t>(x + k)) * 3;
                    YuvToRgb(yy, u, v, rgb.data() + out);
                }
            }
        }
        return true;
    }

    static bool Nv12ToRgb(const uint8_t* y_plane, size_t y_length, const uint8_t* uv_plane,
                          size_t uv_length, std::vector<uint8_t>& rgb, int width, int height,
                          unsigned int y_stride, unsigned int uv_stride, bool nv21) {
        if (!y_plane || !uv_plane || !FitsRgbFrame(width, height) ||
            y_stride < static_cast<unsigned>(width) ||
            uv_stride < static_cast<unsigned>(width) ||
            static_cast<size_t>(height) > y_length / y_stride ||
            static_cast<size_t>((height + 1) / 2) > uv_length / uv_stride) {
            return false;
        }
        rgb.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 3);
        for (int y = 0; y < height; ++y) {
            const uint8_t* y_row = y_plane + static_cast<size_t>(y) * y_stride;
            const uint8_t* uv_row = uv_plane + static_cast<size_t>(y / 2) * uv_stride;
#if defined(__ARM_NEON)
            int x = 0;
            for (; x + 16 <= width; x += 16) {
                const uint8x16_t luma = vld1q_u8(y_row + x);
                const uint8x8x2_t chroma = vld2_u8(uv_row + x);
                const uint8x8x2_t u_pairs = vzip_u8(chroma.val[0], chroma.val[0]);
                const uint8x8x2_t v_pairs = vzip_u8(chroma.val[1], chroma.val[1]);
                const uint8x16_t u = vcombine_u8(u_pairs.val[0], u_pairs.val[1]);
                const uint8x16_t v = vcombine_u8(v_pairs.val[0], v_pairs.val[1]);
                const NeonRgb8 first = NeonYuvToRgb8(
                    vget_low_u8(luma), nv21 ? vget_low_u8(v) : vget_low_u8(u),
                    nv21 ? vget_low_u8(u) : vget_low_u8(v));
                const NeonRgb8 second = NeonYuvToRgb8(
                    vget_high_u8(luma), nv21 ? vget_high_u8(v) : vget_high_u8(u),
                    nv21 ? vget_high_u8(u) : vget_high_u8(v));
                uint8_t* destination =
                    rgb.data() +
                    (static_cast<size_t>(y) * static_cast<size_t>(width) + x) * 3;
                StoreNeonRgb8(destination, first.r, first.g, first.b);
                StoreNeonRgb8(destination + 24, second.r, second.g, second.b);
            }
            for (; x < width; ++x) {
#else
            for (int x = 0; x < width; ++x) {
#endif
                const size_t uv_offset = static_cast<size_t>(x / 2) * 2;
                if (uv_offset + 1 >= uv_stride) return false;
                const int first = uv_row[uv_offset];
                const int second = uv_row[uv_offset + 1];
                const int u = nv21 ? second : first;
                const int v = nv21 ? first : second;
                const size_t output =
                    (static_cast<size_t>(y) * static_cast<size_t>(width) +
                     static_cast<size_t>(x)) *
                    3;
                YuvToRgb(y_row[x], u, v, rgb.data() + output);
            }
        }
        return true;
    }

    int fd_ = -1;
    int width_ = 0;
    int height_ = 0;
    std::array<unsigned int, VIDEO_MAX_PLANES> strides_ = {};
    __u32 pixel_format_ = 0;
    enum v4l2_buf_type buffer_type_ = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    uint32_t plane_count_ = 0;
    bool streaming_ = false;
    bool first_capture_ = true;
    std::vector<MappedBuffer> bufs_;
    RgaYuvConverter rga_converter_;
};

}  // namespace

bool EncodePpm(const CameraFrame& frame, std::string* output) {
    if (!output || !FitsRgbFrame(frame.width, frame.height)) return false;
    const size_t expected = static_cast<size_t>(frame.width) * static_cast<size_t>(frame.height) * 3;
    if (frame.rgb.size() != expected) return false;
    char header[64];
    const int header_len = snprintf(header, sizeof(header), "P6\n%d %d\n255\n", frame.width,
                                    frame.height);
    if (header_len <= 0 || static_cast<size_t>(header_len) >= sizeof(header)) return false;
    output->clear();
    output->reserve(static_cast<size_t>(header_len) + expected);
    output->append(header, static_cast<size_t>(header_len));
    output->append(reinterpret_cast<const char*>(frame.rgb.data()), frame.rgb.size());
    return true;
}

bool WritePpm(const std::string& path, const CameraFrame& frame) {
    std::string ppm;
    if (!EncodePpm(frame, &ppm)) return false;
    FILE* file = fopen(path.c_str(), "wb");
    if (!file) return false;
    const size_t written = fwrite(ppm.data(), 1, ppm.size(), file);
    const int close_result = fclose(file);
    return written == ppm.size() && close_result == 0;
}

std::vector<CameraMode> EnumerateCameraModes() {
#if CAMERA_ENABLE
    std::vector<CameraMode> modes;
    for (int index = 0; index <= 63; ++index) {
        char device_name[32];
        snprintf(device_name, sizeof(device_name), "/dev/video%d", index);
        const int fd = ::open(device_name, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        struct v4l2_capability cap = {};
        if (ioctl(fd, VIDIOC_QUERYCAP, &cap) != 0) {
            ::close(fd);
            continue;
        }
        const __u32 capabilities = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                                       ? cap.device_caps
                                       : cap.capabilities;
        const bool single = (capabilities & V4L2_CAP_VIDEO_CAPTURE) != 0;
        const bool multi = (capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE) != 0;
        if (!(capabilities & V4L2_CAP_STREAMING) || (!single && !multi)) {
            ::close(fd);
            continue;
        }

        const std::string device(device_name);
        const enum v4l2_buf_type types[] = {V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                           V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE};
        for (enum v4l2_buf_type type : types) {
            if ((type == V4L2_BUF_TYPE_VIDEO_CAPTURE && !single) ||
                (type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE && !multi)) {
                continue;
            }
            for (uint32_t fmt_index = 0;; ++fmt_index) {
                struct v4l2_fmtdesc format = {};
                format.index = fmt_index;
                format.type = type;
                if (ioctl(fd, VIDIOC_ENUM_FMT, &format) != 0) break;
                if (!SupportedPixelFormat(format.pixelformat)) continue;
                const std::string label = PixelFormatLabel(format.pixelformat);
                for (uint32_t size_index = 0;; ++size_index) {
                    struct v4l2_frmsizeenum size = {};
                    size.index = size_index;
                    size.pixel_format = format.pixelformat;
                    if (ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &size) != 0) break;
                    if (size.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
                        AppendCameraMode(&modes, device, label,
                                         static_cast<int>(size.discrete.width),
                                         static_cast<int>(size.discrete.height));
                    } else if (size.type == V4L2_FRMSIZE_TYPE_STEPWISE ||
                               size.type == V4L2_FRMSIZE_TYPE_CONTINUOUS) {
                        const int min_w = static_cast<int>(size.stepwise.min_width);
                        const int min_h = static_cast<int>(size.stepwise.min_height);
                        const int max_w = static_cast<int>(size.stepwise.max_width);
                        const int max_h = static_cast<int>(size.stepwise.max_height);
                        AppendCameraMode(&modes, device, label, min_w, min_h);
                        AppendCameraMode(&modes, device, label, max_w, max_h);
                    }
                }
            }
        }
        ::close(fd);
    }
    return modes;
#else
    return {};
#endif
}

CameraDevice* CreateCameraDevice(const CameraMode& mode) {
#if CAMERA_ENABLE
    if (mode.device.empty() || mode.format.empty() ||
        !ValidDimensions(mode.width, mode.height)) {
        ZI_LOGW(TAG, "没有可用的摄像头模式");
        return nullptr;
    }
    auto* camera = new V4l2CameraDevice();
    if (camera->Open(mode)) {
        ZI_LOGI(TAG, "使用 V4L2 摄像头：%s %s %dx%d", mode.device.c_str(),
                mode.format.c_str(), mode.width, mode.height);
        return camera;
    }
    delete camera;
    ZI_LOGW(TAG, "摄像头模式不可用：%s %s %dx%d", mode.device.c_str(),
            mode.format.c_str(), mode.width, mode.height);
    return nullptr;
#else
    (void)mode;
    ZI_LOGI(TAG, "摄像头在编译时已禁用");
    return nullptr;
#endif
}

}  // namespace hal
}  // namespace zhi
