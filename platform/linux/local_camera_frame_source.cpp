// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/local_camera_frame_source.h"

#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/platform/local_camera_pixel_conversion.h"

#include <linux/videodev2.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::platform {
namespace {

using nudglet::diagnostics::LocalDropCameraFrame;
using nudglet::diagnostics::LocalDropCameraFrameSource;
using namespace std::chrono_literals;

constexpr std::size_t kMaximumMappedCameraBufferBytes = 4U << 20U;
constexpr std::uint32_t kRequestedCameraBufferCount = 2U;
constexpr unsigned int kMaximumVideoDeviceIndex = 31U;

void wipe_mapping(void* address, std::size_t length) noexcept;

class FileDescriptor final {
public:
    explicit FileDescriptor(int value = -1) noexcept : value_(value) {}
    ~FileDescriptor() { reset(); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    FileDescriptor(FileDescriptor&& other) noexcept : value_(std::exchange(other.value_, -1)) {}
    FileDescriptor& operator=(FileDescriptor&& other) noexcept {
        if (this != &other) reset(std::exchange(other.value_, -1));
        return *this;
    }
    [[nodiscard]] int get() const noexcept { return value_; }
    void reset(int value = -1) noexcept {
        if (value_ >= 0) (void)::close(value_);
        value_ = value;
    }

private:
    int value_;
};

struct MappedCameraBuffer {
    void* address{MAP_FAILED};
    std::size_t length{};
};

class MappedCameraBuffers final {
public:
    MappedCameraBuffers() = default;
    ~MappedCameraBuffers() { clear(); }
    MappedCameraBuffers(const MappedCameraBuffers&) = delete;
    MappedCameraBuffers& operator=(const MappedCameraBuffers&) = delete;
    [[nodiscard]] std::vector<MappedCameraBuffer>& values() noexcept { return buffers_; }
    [[nodiscard]] std::vector<MappedCameraBuffer> release() noexcept { return std::move(buffers_); }

private:
    void clear() noexcept {
        for (auto& buffer : buffers_) {
            wipe_mapping(buffer.address, buffer.length);
            if (buffer.address != MAP_FAILED) (void)::munmap(buffer.address, buffer.length);
        }
        buffers_.clear();
    }
    std::vector<MappedCameraBuffer> buffers_;
};

[[nodiscard]] OperationError camera_failure(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationError system_camera_error(int error) {
    if (error == EACCES || error == EPERM) {
        return camera_failure(OperationErrorCode::permission_denied,
            "Linux denied camera access. Check device permissions and desktop camera privacy settings.");
    }
    if (error == EBUSY) {
        return camera_failure(OperationErrorCode::io_error,
            "The camera is already in use. Close the other camera application and try again.");
    }
    return camera_failure(OperationErrorCode::io_error,
        "Linux could not open or read the camera. Check that the device is connected and enabled.");
}

[[nodiscard]] int retry_ioctl(int descriptor, unsigned long request, void* argument) noexcept {
    int result{};
    do {
        result = ::ioctl(descriptor, request, argument);
    } while (result < 0 && errno == EINTR);
    return result;
}

void wipe_mapping(void* address, std::size_t length) noexcept {
    if (address == MAP_FAILED || address == nullptr) return;
    volatile std::uint8_t* bytes = static_cast<volatile std::uint8_t*>(address);
    for (std::size_t index = 0U; index < length; ++index) bytes[index] = 0U;
}

class V4l2CameraFrameSource final : public LocalDropCameraFrameSource {
public:
    V4l2CameraFrameSource(FileDescriptor descriptor, std::uint32_t width, std::uint32_t height,
                          std::size_t row_stride, std::uint32_t pixel_format,
                          std::vector<MappedCameraBuffer> buffers) noexcept
        : descriptor_(std::move(descriptor)), width_(width), height_(height), row_stride_(row_stride),
          pixel_format_(pixel_format), buffers_(std::move(buffers)), streaming_(true) {}

    ~V4l2CameraFrameSource() override {
        if (streaming_) {
            v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            (void)retry_ioctl(descriptor_.get(), VIDIOC_STREAMOFF, &type);
        }
        for (auto& buffer : buffers_) {
            wipe_mapping(buffer.address, buffer.length);
            if (buffer.address != MAP_FAILED) (void)::munmap(buffer.address, buffer.length);
            buffer.address = MAP_FAILED;
            buffer.length = 0U;
        }
        buffers_.clear();
    }

    [[nodiscard]] OperationResult<std::optional<LocalDropCameraFrame>> next_frame(
        std::chrono::steady_clock::time_point deadline, std::stop_token cancellation) override {
        for (;;) {
            if (cancellation.stop_requested())
                return camera_failure(OperationErrorCode::cancelled, "Live camera scanning was cancelled.");
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                return camera_failure(OperationErrorCode::not_found,
                    "The live camera scan reached its time limit.");
            const auto wait = std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
            const int timeout = static_cast<int>(std::clamp<std::int64_t>(wait.count(), 1, 50));
            pollfd event{descriptor_.get(), POLLIN | POLLPRI, 0};
            const int ready = ::poll(&event, 1U, timeout);
            if (ready < 0) {
                if (errno == EINTR) continue;
                return system_camera_error(errno);
            }
            if (ready == 0) continue;
            if ((event.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
                return camera_failure(OperationErrorCode::io_error,
                    "The camera stream stopped unexpectedly. Check that the device is still connected.");
            if ((event.revents & (POLLIN | POLLPRI)) == 0) continue;

            v4l2_buffer buffer{};
            buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            buffer.memory = V4L2_MEMORY_MMAP;
            if (retry_ioctl(descriptor_.get(), VIDIOC_DQBUF, &buffer) < 0) {
                if (errno == EAGAIN || errno == EINTR) continue;
                return system_camera_error(errno);
            }
            if (buffer.index >= buffers_.size())
                return camera_failure(OperationErrorCode::io_error,
                    "The camera returned a frame outside its negotiated buffer set.");
            const auto& mapped = buffers_[buffer.index];
            OperationResult<std::optional<LocalDropCameraFrame>> frame_result =
                camera_failure(OperationErrorCode::io_error, "The camera returned an invalid frame buffer.");
            if (buffer.bytesused <= mapped.length && buffer.bytesused > 0U) {
                const auto bytes = std::span<const std::uint8_t>(
                    static_cast<const std::uint8_t*>(mapped.address), buffer.bytesused);
                frame_result = decode_frame(bytes, cancellation);
            }
            if (retry_ioctl(descriptor_.get(), VIDIOC_QBUF, &buffer) < 0)
                return system_camera_error(errno);
            return frame_result;
        }
    }

    [[nodiscard]] static OperationResult<std::unique_ptr<LocalDropCameraFrameSource>>
    open_device(const std::string& path) {
        FileDescriptor descriptor(::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
        if (descriptor.get() < 0) {
            if (errno == ENOENT || errno == ENOTDIR)
                return camera_failure(OperationErrorCode::not_found, "No camera is present at this device index.");
            return system_camera_error(errno);
        }
        struct stat metadata {};
        if (::fstat(descriptor.get(), &metadata) < 0 || !S_ISCHR(metadata.st_mode)) {
            return camera_failure(OperationErrorCode::unsupported,
                "The selected local camera endpoint is not a character device.");
        }

        v4l2_capability capability{};
        if (retry_ioctl(descriptor.get(), VIDIOC_QUERYCAP, &capability) < 0)
            return system_camera_error(errno);
        const std::uint32_t device_capabilities = capability.device_caps != 0U
            ? capability.device_caps : capability.capabilities;
        if ((device_capabilities & V4L2_CAP_VIDEO_CAPTURE) == 0U ||
            (device_capabilities & V4L2_CAP_STREAMING) == 0U) {
            return camera_failure(OperationErrorCode::unsupported,
                "The local camera does not offer a supported single-plane streaming capture mode.");
        }

        v4l2_format format{};
        format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        format.fmt.pix.width = nudglet::diagnostics::kLocalDropCameraMaximumDimension;
        format.fmt.pix.height = 720U;
        format.fmt.pix.field = V4L2_FIELD_ANY;
        bool format_selected{};
        constexpr std::array<std::uint32_t, 3U> formats{
            V4L2_PIX_FMT_YUYV, V4L2_PIX_FMT_RGB24, V4L2_PIX_FMT_MJPEG};
        for (const auto pixel_format : formats) {
            format.fmt.pix.pixelformat = pixel_format;
            if (retry_ioctl(descriptor.get(), VIDIOC_S_FMT, &format) < 0 ||
                format.fmt.pix.pixelformat != pixel_format) continue;
            format_selected = true;
            break;
        }
        if (!format_selected) {
            return camera_failure(OperationErrorCode::unsupported,
                "The local camera has no bounded YUYV, RGB24, or MJPEG capture mode.");
        }
        const std::uint32_t width = format.fmt.pix.width;
        const std::uint32_t height = format.fmt.pix.height;
        if (width == 0U || height == 0U ||
            width > nudglet::diagnostics::kLocalDropCameraMaximumDimension ||
            height > nudglet::diagnostics::kLocalDropCameraMaximumDimension ||
            static_cast<std::uint64_t>(width) * height > nudglet::diagnostics::kLocalDropCameraMaximumPixels) {
            return camera_failure(OperationErrorCode::unsupported,
                "The local camera selected a frame size outside the live scan limits.");
        }
        const std::size_t minimum_stride = format.fmt.pix.pixelformat == V4L2_PIX_FMT_YUYV
            ? static_cast<std::size_t>(width) * 2U
            : (format.fmt.pix.pixelformat == V4L2_PIX_FMT_RGB24
                ? static_cast<std::size_t>(width) * 3U : 0U);
        const std::size_t row_stride = format.fmt.pix.bytesperline == 0U
            ? minimum_stride : format.fmt.pix.bytesperline;
        if ((minimum_stride != 0U && row_stride < minimum_stride) ||
            (minimum_stride != 0U && height > std::numeric_limits<std::size_t>::max() / row_stride)) {
            return camera_failure(OperationErrorCode::unsupported,
                "The local camera selected a frame layout outside the bounded capture limits.");
        }
        const std::size_t required_bytes = minimum_stride == 0U
            ? static_cast<std::size_t>(format.fmt.pix.sizeimage) : row_stride * height;
        if (required_bytes == 0U ||
            required_bytes > kMaximumMappedCameraBufferBytes ||
            format.fmt.pix.sizeimage > kMaximumMappedCameraBufferBytes) {
            return camera_failure(OperationErrorCode::unsupported,
                "The local camera selected a frame layout outside the bounded capture limits.");
        }

        v4l2_streamparm stream_parameters{};
        stream_parameters.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (retry_ioctl(descriptor.get(), VIDIOC_G_PARM, &stream_parameters) == 0 &&
            (stream_parameters.parm.capture.capability & V4L2_CAP_TIMEPERFRAME) != 0U) {
            stream_parameters.parm.capture.timeperframe.numerator = 1U;
            stream_parameters.parm.capture.timeperframe.denominator = 4U;
            (void)retry_ioctl(descriptor.get(), VIDIOC_S_PARM, &stream_parameters);
        }

        v4l2_requestbuffers request{};
        request.count = kRequestedCameraBufferCount;
        request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        request.memory = V4L2_MEMORY_MMAP;
        if (retry_ioctl(descriptor.get(), VIDIOC_REQBUFS, &request) < 0 ||
            request.count != kRequestedCameraBufferCount) {
            return camera_failure(OperationErrorCode::unsupported,
                "The local camera could not provide the two bounded streaming buffers required for capture.");
        }

        MappedCameraBuffers mapped_buffers;
        auto& buffers = mapped_buffers.values();
        try {
            buffers.reserve(kRequestedCameraBufferCount);
            for (std::uint32_t index = 0U; index < kRequestedCameraBufferCount; ++index) {
                v4l2_buffer query{};
                query.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
                query.memory = V4L2_MEMORY_MMAP;
                query.index = index;
                if (retry_ioctl(descriptor.get(), VIDIOC_QUERYBUF, &query) < 0 ||
                    query.length == 0U || query.length > kMaximumMappedCameraBufferBytes) {
                    return camera_failure(OperationErrorCode::unsupported,
                        "The local camera buffer exceeds the bounded capture size.");
                }
                void* address = ::mmap(nullptr, query.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                       descriptor.get(), static_cast<off_t>(query.m.offset));
                if (address == MAP_FAILED)
                    return system_camera_error(errno);
                buffers.push_back({address, query.length});
                if (retry_ioctl(descriptor.get(), VIDIOC_QBUF, &query) < 0)
                    return system_camera_error(errno);
            }
        } catch (const std::bad_alloc&) {
            return camera_failure(OperationErrorCode::internal_error,
                "Memory was unavailable for bounded camera capture buffers.");
        }

        v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (retry_ioctl(descriptor.get(), VIDIOC_STREAMON, &type) < 0) {
            return system_camera_error(errno);
        }
        try {
            return std::unique_ptr<LocalDropCameraFrameSource>(new V4l2CameraFrameSource(
                std::move(descriptor), width, height, row_stride, format.fmt.pix.pixelformat,
                mapped_buffers.release()));
        } catch (const std::bad_alloc&) {
            (void)retry_ioctl(descriptor.get(), VIDIOC_STREAMOFF, &type);
            return camera_failure(OperationErrorCode::internal_error,
                "Memory was unavailable for the camera capture session.");
        }
    }

private:
    [[nodiscard]] OperationResult<std::optional<LocalDropCameraFrame>> decode_frame(
        std::span<const std::uint8_t> bytes, std::stop_token cancellation) const {
        if (pixel_format_ == V4L2_PIX_FMT_YUYV) {
            auto converted = convert_local_drop_yuyv_frame_to_rgb24(bytes, width_, height_, row_stride_, cancellation);
            if (const auto* failure = std::get_if<OperationError>(&converted)) return *failure;
            return std::optional<LocalDropCameraFrame>{
                std::get<LocalDropCameraFrame>(std::move(converted))};
        }
        if (pixel_format_ == V4L2_PIX_FMT_RGB24) {
            const std::size_t output_stride = static_cast<std::size_t>(width_) * 3U;
            if (height_ > std::numeric_limits<std::size_t>::max() / row_stride_ ||
                bytes.size() < row_stride_ * height_ || row_stride_ < output_stride) {
                return camera_failure(OperationErrorCode::io_error,
                    "The camera returned an incomplete RGB24 frame.");
            }
            LocalDropCameraFrame frame;
            frame.width = width_;
            frame.height = height_;
            frame.row_stride = output_stride;
            try {
                frame.rgb24.resize(output_stride * height_);
            } catch (const std::bad_alloc&) {
                return camera_failure(OperationErrorCode::internal_error,
                    "Memory was unavailable for a bounded camera frame.");
            }
            for (std::uint32_t row = 0U; row < height_; ++row) {
                if (cancellation.stop_requested())
                    return camera_failure(OperationErrorCode::cancelled, "Live camera scanning was cancelled.");
                std::copy_n(bytes.data() + static_cast<std::size_t>(row) * row_stride_, output_stride,
                            frame.rgb24.data() + static_cast<std::size_t>(row) * output_stride);
            }
            return std::optional<LocalDropCameraFrame>{std::move(frame)};
        }

        nudglet::diagnostics::RasterImageDecodeOptions options;
        options.maximum_input_bytes = kMaximumMappedCameraBufferBytes;
        options.maximum_pixels = nudglet::diagnostics::kLocalDropCameraMaximumPixels;
        options.maximum_dimension = nudglet::diagnostics::kLocalDropCameraMaximumDimension;
        options.maximum_output_bytes = nudglet::diagnostics::kLocalDropCameraMaximumFrameBytes;
        auto decoded = nudglet::diagnostics::decode_raster_image_bytes(bytes, options, cancellation);
        if (const auto* failure = std::get_if<OperationError>(&decoded)) {
            if (failure->code == OperationErrorCode::cancelled) return *failure;
            return camera_failure(failure->code,
                "The bounded MJPEG camera frame could not be decoded.");
        }
        auto image = std::get<nudglet::diagnostics::DecodedRasterImage>(std::move(decoded));
        LocalDropCameraFrame frame;
        frame.width = image.width;
        frame.height = image.height;
        frame.row_stride = image.row_stride;
        frame.rgb24 = std::move(image.rgb24);
        if (frame.width == 0U || frame.height == 0U ||
            frame.width > nudglet::diagnostics::kLocalDropCameraMaximumDimension ||
            frame.height > nudglet::diagnostics::kLocalDropCameraMaximumDimension ||
            frame.rgb24.size() > nudglet::diagnostics::kLocalDropCameraMaximumFrameBytes) {
            return camera_failure(OperationErrorCode::invalid_input,
                "The decoded MJPEG frame exceeds the live camera scan limits.");
        }
        return std::optional<LocalDropCameraFrame>{std::move(frame)};
    }

    FileDescriptor descriptor_;
    std::uint32_t width_{};
    std::uint32_t height_{};
    std::size_t row_stride_{};
    std::uint32_t pixel_format_{};
    std::vector<MappedCameraBuffer> buffers_;
    bool streaming_{};
};

} // namespace

OperationResult<std::unique_ptr<diagnostics::LocalDropCameraFrameSource>>
make_native_local_camera_frame_source() {
    bool found_access_denied{};
    bool found_device{};
    OperationError last_error{OperationErrorCode::not_found,
        "No supported local V4L2 camera device is available."};
    try {
        for (unsigned int index = 0U; index <= kMaximumVideoDeviceIndex; ++index) {
            const std::string path = "/dev/video" + std::to_string(index);
            auto opened = V4l2CameraFrameSource::open_device(path);
            if (auto* source = std::get_if<std::unique_ptr<LocalDropCameraFrameSource>>(&opened))
                return std::move(*source);
            auto error = std::get<OperationError>(std::move(opened));
            if (error.code == OperationErrorCode::not_found) continue;
            found_device = true;
            found_access_denied |= error.code == OperationErrorCode::permission_denied;
            last_error = std::move(error);
        }
    } catch (const std::bad_alloc&) {
        return camera_failure(OperationErrorCode::internal_error,
            "Memory was unavailable while enumerating local camera devices.");
    }
    if (found_access_denied) {
        return camera_failure(OperationErrorCode::permission_denied,
            "Linux denied access to the local camera. Check device permissions and desktop privacy settings.");
    }
    if (found_device) return last_error;
    return camera_failure(OperationErrorCode::not_found,
        "No local video capture device was found under /dev/video*.");
}

} // namespace nudglet::platform
