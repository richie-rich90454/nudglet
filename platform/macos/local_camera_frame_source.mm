// SPDX-License-Identifier: GPL-3.0-only
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <dispatch/dispatch.h>

#include "nudglet/platform/local_camera_frame_source.h"

#include "nudglet/platform/local_camera_bgra_conversion.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stop_token>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::platform::local_camera_detail {

using nudglet::diagnostics::LocalDropCameraFrame;
using nudglet::diagnostics::LocalDropCameraFrameSource;
using namespace std::chrono_literals;

constexpr std::size_t kMaximumCapturedBgraBytes = 4U << 20U;
constexpr auto kMinimumCallbackInterval = 250ms;
constexpr auto kCancellationPollInterval = 50ms;

void wipe_bytes(std::vector<std::uint8_t>& bytes) noexcept {
    volatile std::uint8_t* data = bytes.empty() ? nullptr : bytes.data();
    for (std::size_t index = 0U; index < bytes.size(); ++index) data[index] = 0U;
    bytes.clear();
}

struct CapturedBgraFrame final {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    std::vector<std::uint8_t> pixels;

    CapturedBgraFrame() = default;
    CapturedBgraFrame(CapturedBgraFrame&& other) noexcept
        : width(std::exchange(other.width, 0U)), height(std::exchange(other.height, 0U)),
          row_stride(std::exchange(other.row_stride, 0U)), pixels(std::move(other.pixels)) {}
    CapturedBgraFrame& operator=(CapturedBgraFrame&& other) noexcept {
        if (this != &other) {
            wipe_bytes(pixels);
            width = std::exchange(other.width, 0U);
            height = std::exchange(other.height, 0U);
            row_stride = std::exchange(other.row_stride, 0U);
            pixels = std::move(other.pixels);
        }
        return *this;
    }
    CapturedBgraFrame(const CapturedBgraFrame&) = delete;
    CapturedBgraFrame& operator=(const CapturedBgraFrame&) = delete;
    ~CapturedBgraFrame() { wipe_bytes(pixels); }
};

class CaptureMailbox final {
public:
    [[nodiscard]] bool begin_callback() {
        std::lock_guard lock(mutex_);
        if (closed_ || failure_) return false;
        const auto now = std::chrono::steady_clock::now();
        if (now < next_callback_) return false;
        next_callback_ = now + kMinimumCallbackInterval;
        return true;
    }

    void publish(CapturedBgraFrame frame) {
        {
            std::lock_guard lock(mutex_);
            if (closed_ || failure_) return;
            frame_ = std::move(frame);
            frame_ready_ = true;
        }
        condition_.notify_all();
    }

    void fail(OperationErrorCode code, const char* message) {
        {
            std::lock_guard lock(mutex_);
            if (closed_ || failure_) return;
            failure_ = OperationError{code, message};
            frame_ = CapturedBgraFrame{};
            frame_ready_ = false;
        }
        condition_.notify_all();
    }

    [[nodiscard]] OperationResult<CapturedBgraFrame> wait_for_frame(
        std::chrono::steady_clock::time_point deadline, std::stop_token cancellation) {
        std::unique_lock lock(mutex_);
        while (!frame_ready_ && !failure_ && !closed_) {
            if (cancellation.stop_requested())
                return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                return OperationError{OperationErrorCode::not_found,
                    "The live camera scan reached its time limit."};
            condition_.wait_until(lock, std::min(deadline, now + kCancellationPollInterval));
        }
        if (cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
        if (failure_) return *failure_;
        if (closed_)
            return OperationError{OperationErrorCode::io_error,
                "The local camera capture session was closed."};
        frame_ready_ = false;
        return std::move(frame_);
    }

    void close() noexcept {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
            frame_ready_ = false;
            frame_ = CapturedBgraFrame{};
        }
        condition_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
    CapturedBgraFrame frame_;
    std::optional<OperationError> failure_;
    std::chrono::steady_clock::time_point next_callback_{};
    bool frame_ready_{};
    bool closed_{};
};

struct PermissionRequest final {
    std::mutex mutex;
    std::condition_variable condition;
    bool started{};
    bool complete{};
    bool granted{};
};

[[nodiscard]] OperationError permission_error() {
    return {OperationErrorCode::permission_denied,
        "macOS denied camera access. Allow Nudglet to use the camera in System Settings > Privacy & Security > Camera."};
}

[[nodiscard]] OperationError camera_error(OperationErrorCode code, const char* message) {
    return {code, message};
}

} // namespace nudglet::platform::local_camera_detail

@interface NudgletLocalCameraVideoDelegate : NSObject<AVCaptureVideoDataOutputSampleBufferDelegate> {
@private
    std::shared_ptr<nudglet::platform::local_camera_detail::CaptureMailbox> _mailbox;
}
- (instancetype)initWithMailbox:(std::shared_ptr<nudglet::platform::local_camera_detail::CaptureMailbox>)mailbox;
@end

@implementation NudgletLocalCameraVideoDelegate
- (instancetype)initWithMailbox:(std::shared_ptr<nudglet::platform::local_camera_detail::CaptureMailbox>)mailbox {
    self = [super init];
    if (self != nil) _mailbox = std::move(mailbox);
    return self;
}

- (void)captureOutput:(AVCaptureOutput*)output
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
           fromConnection:(AVCaptureConnection*)connection {
    using namespace nudglet;
    using namespace nudglet::platform::local_camera_detail;
    (void)output;
    (void)connection;
    @autoreleasepool {
        if (!_mailbox || !_mailbox->begin_callback()) return;
        CVPixelBufferRef pixelBuffer = CMSampleBufferGetImageBuffer(sampleBuffer);
        if (pixelBuffer == nullptr || CVPixelBufferIsPlanar(pixelBuffer) ||
            CVPixelBufferGetPixelFormatType(pixelBuffer) != kCVPixelFormatType_32BGRA) {
            _mailbox->fail(OperationErrorCode::io_error,
                "macOS returned a camera frame in an unsupported bounded pixel format.");
            return;
        }

        const std::size_t width = CVPixelBufferGetWidth(pixelBuffer);
        const std::size_t height = CVPixelBufferGetHeight(pixelBuffer);
        const std::size_t rowStride = CVPixelBufferGetBytesPerRow(pixelBuffer);
        if (width == 0U || height == 0U ||
            width > diagnostics::kLocalDropCameraMaximumDimension ||
            height > diagnostics::kLocalDropCameraMaximumDimension ||
            static_cast<std::uint64_t>(width) * height > diagnostics::kLocalDropCameraMaximumPixels ||
            width > std::numeric_limits<std::size_t>::max() / 4U ||
            rowStride < width * 4U || height > std::numeric_limits<std::size_t>::max() / rowStride ||
            rowStride * height > kMaximumCapturedBgraBytes) {
            _mailbox->fail(OperationErrorCode::unsupported,
                "macOS selected a camera frame outside the bounded live scan limits.");
            return;
        }

        if (CVPixelBufferLockBaseAddress(pixelBuffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
            _mailbox->fail(OperationErrorCode::io_error,
                "macOS could not read a bounded frame from the local camera.");
            return;
        }
        struct PixelBufferUnlock final {
            CVPixelBufferRef buffer;
            ~PixelBufferUnlock() { (void)CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly); }
        } unlock{pixelBuffer};

        const auto* base = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddress(pixelBuffer));
        if (base == nullptr) {
            _mailbox->fail(OperationErrorCode::io_error,
                "macOS returned an empty frame from the local camera.");
            return;
        }
        CapturedBgraFrame frame;
        frame.width = static_cast<std::uint32_t>(width);
        frame.height = static_cast<std::uint32_t>(height);
        frame.row_stride = width * 4U;
        try {
            frame.pixels.resize(frame.row_stride * height);
        } catch (const std::bad_alloc&) {
            _mailbox->fail(OperationErrorCode::internal_error,
                "Memory was unavailable for a bounded camera frame.");
            return;
        }
        for (std::size_t row = 0U; row < height; ++row) {
            std::copy_n(base + row * rowStride, frame.row_stride,
                        frame.pixels.data() + row * frame.row_stride);
        }
        _mailbox->publish(std::move(frame));
    }
}
@end

namespace nudglet::platform {
namespace {

using namespace local_camera_detail;

class MacOsCameraFrameSource final : public LocalDropCameraFrameSource {
public:
    MacOsCameraFrameSource()
        : mailbox_(std::make_shared<CaptureMailbox>()), permission_(std::make_shared<PermissionRequest>()) {}

    ~MacOsCameraFrameSource() override {
        @autoreleasepool {
            mailbox_->close();
            if (output_ != nil) [output_ setSampleBufferDelegate:nil queue:nullptr];
            if (session_ != nil && session_.isRunning) [session_ stopRunning];
            if (callback_queue_ != nullptr) dispatch_sync(callback_queue_, ^{});
            delegate_ = nil;
            output_ = nil;
            session_ = nil;
            restore_device_configuration();
            callback_queue_ = nullptr;
            device_ = nil;
            selected_format_ = nil;
        }
    }

    [[nodiscard]] OperationResult<std::optional<LocalDropCameraFrame>> next_frame(
        std::chrono::steady_clock::time_point deadline, std::stop_token cancellation) override {
        @autoreleasepool {
        if (cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
        if (std::chrono::steady_clock::now() >= deadline)
            return OperationError{OperationErrorCode::not_found,
                "The live camera scan reached its time limit."};

        auto authorized = ensure_permission(deadline, cancellation);
        if (const auto* failure = std::get_if<OperationError>(&authorized)) return *failure;
        if (!started_) {
            if (cancellation.stop_requested())
                return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
            if (std::chrono::steady_clock::now() >= deadline)
                return OperationError{OperationErrorCode::not_found,
                    "The live camera scan reached its time limit."};
            auto started = start_capture();
            if (const auto* failure = std::get_if<OperationError>(&started)) return *failure;
            started_ = true;
        }
        if (cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};

        auto captured = mailbox_->wait_for_frame(deadline, cancellation);
        if (const auto* failure = std::get_if<OperationError>(&captured)) return *failure;
        auto pixels = std::get<CapturedBgraFrame>(std::move(captured));
        auto converted = convert_local_drop_bgra_frame_to_rgb24(
            pixels.pixels, pixels.width, pixels.height, pixels.row_stride, cancellation);
        if (const auto* failure = std::get_if<OperationError>(&converted)) return *failure;
        return std::optional<LocalDropCameraFrame>{
            std::get<LocalDropCameraFrame>(std::move(converted))};
        }
    }

private:
    [[nodiscard]] OperationResult<bool> ensure_permission(
        std::chrono::steady_clock::time_point deadline, std::stop_token cancellation) {
        const AVAuthorizationStatus status = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
        if (status == AVAuthorizationStatusAuthorized) return true;
        if (status == AVAuthorizationStatusDenied || status == AVAuthorizationStatusRestricted)
            return permission_error();
        if (status != AVAuthorizationStatusNotDetermined)
            return camera_error(OperationErrorCode::io_error,
                "macOS could not determine local camera permission status.");

        bool request_permission{};
        {
            std::lock_guard lock(permission_->mutex);
            if (!permission_->started) {
                permission_->started = true;
                request_permission = true;
            }
        }
        if (request_permission) {
            const auto request = permission_;
            [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo
                                     completionHandler:^(BOOL granted) {
                {
                    std::lock_guard lock(request->mutex);
                    request->complete = true;
                    request->granted = granted == YES;
                }
                request->condition.notify_all();
            }];
        }

        std::unique_lock lock(permission_->mutex);
        while (!permission_->complete) {
            if (cancellation.stop_requested())
                return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                return OperationError{OperationErrorCode::not_found,
                    "The live camera scan reached its time limit while waiting for camera permission."};
            permission_->condition.wait_until(lock, std::min(deadline, now + kCancellationPollInterval));
        }
        if (!permission_->granted) return permission_error();
        return true;
    }

    [[nodiscard]] OperationResult<bool> start_capture() {
        AVCaptureDevice* camera = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
        if (camera == nil)
            return camera_error(OperationErrorCode::not_found,
                "No local video capture device is available on this Mac.");

        AVCaptureDeviceFormat* best_format = nil;
        std::uint64_t best_pixels{};
        for (AVCaptureDeviceFormat* format in camera.formats) {
            const CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(format.formatDescription);
            if (dimensions.width <= 0 || dimensions.height <= 0) continue;
            const auto width = static_cast<std::uint32_t>(dimensions.width);
            const auto height = static_cast<std::uint32_t>(dimensions.height);
            const std::uint64_t pixels = static_cast<std::uint64_t>(width) * height;
            if (width > diagnostics::kLocalDropCameraMaximumDimension ||
                height > diagnostics::kLocalDropCameraMaximumDimension ||
                pixels > diagnostics::kLocalDropCameraMaximumPixels || pixels <= best_pixels) continue;
            best_format = format;
            best_pixels = pixels;
        }
        if (best_format == nil)
            return camera_error(OperationErrorCode::unsupported,
                "The local camera has no capture mode within the live scan dimensions.");

        NSError* configuration_error = nil;
        if (![camera lockForConfiguration:&configuration_error])
            return camera_error(OperationErrorCode::io_error,
                "macOS could not configure the local camera for bounded capture.");
        device_ = camera;
        original_format_ = camera.activeFormat;
        original_minimum_frame_duration_ = camera.activeVideoMinFrameDuration;
        selected_format_ = best_format;
        camera.activeFormat = best_format;
        for (AVFrameRateRange* range in best_format.videoSupportedFrameRateRanges) {
            if (range.minFrameRate <= 4.0 && range.maxFrameRate >= 4.0) {
                camera.activeVideoMinFrameDuration = CMTimeMake(1, 4);
                break;
            }
        }
        [camera unlockForConfiguration];

        NSError* input_error = nil;
        AVCaptureDeviceInput* input = [AVCaptureDeviceInput deviceInputWithDevice:camera error:&input_error];
        if (input == nil) {
            restore_device_configuration();
            return camera_error(OperationErrorCode::io_error,
                "macOS could not open the local camera capture input.");
        }

        AVCaptureSession* session = [AVCaptureSession new];
        AVCaptureVideoDataOutput* output = [AVCaptureVideoDataOutput new];
        dispatch_queue_t queue = dispatch_queue_create("com.nudglet.local-camera-capture", DISPATCH_QUEUE_SERIAL);
        NudgletLocalCameraVideoDelegate* delegate = [[NudgletLocalCameraVideoDelegate alloc]
            initWithMailbox:mailbox_];
        if (session == nil || output == nil || queue == nullptr || delegate == nil) {
            restore_device_configuration();
            return camera_error(OperationErrorCode::internal_error,
                "macOS could not allocate a bounded local camera capture session.");
        }

        output.videoSettings = @{
            (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA)
        };
        output.alwaysDiscardsLateVideoFrames = YES;
        NSArray<NSNumber*>* formats = output.availableVideoCVPixelFormatTypes;
        if (![formats containsObject:@(kCVPixelFormatType_32BGRA)]) {
            restore_device_configuration();
            return camera_error(OperationErrorCode::unsupported,
                "macOS cannot provide the bounded BGRA camera format required by the local scanner.");
        }

        [session beginConfiguration];
        if (![session canAddInput:input] || ![session canAddOutput:output]) {
            [session commitConfiguration];
            restore_device_configuration();
            return camera_error(OperationErrorCode::unsupported,
                "macOS cannot attach the local camera to a bounded capture session.");
        }
        [session addInput:input];
        [session addOutput:output];
        if (![session canSetSessionPreset:AVCaptureSessionPresetInputPriority]) {
            [session removeOutput:output];
            [session removeInput:input];
            [session commitConfiguration];
            restore_device_configuration();
            return camera_error(OperationErrorCode::unsupported,
                "macOS cannot configure the local camera for bounded input-priority capture.");
        }
        session.sessionPreset = AVCaptureSessionPresetInputPriority;
        [session commitConfiguration];

        session_ = session;
        output_ = output;
        callback_queue_ = queue;
        delegate_ = delegate;
        [output_ setSampleBufferDelegate:delegate_ queue:callback_queue_];
        [session_ startRunning];
        if (!session_.isRunning) {
            [output_ setSampleBufferDelegate:nil queue:nullptr];
            session_ = nil;
            output_ = nil;
            delegate_ = nil;
            callback_queue_ = nullptr;
            restore_device_configuration();
            return camera_error(OperationErrorCode::io_error,
                "macOS could not start local camera capture. Check that the camera is connected and available.");
        }
        return true;
    }

    void restore_device_configuration() noexcept {
        if (device_ == nil || selected_format_ == nil) return;
        NSError* error = nil;
        if ([device_ lockForConfiguration:&error]) {
            device_.activeFormat = original_format_;
            device_.activeVideoMinFrameDuration = original_minimum_frame_duration_;
            [device_ unlockForConfiguration];
        }
        selected_format_ = nil;
        original_format_ = nil;
    }

    std::shared_ptr<CaptureMailbox> mailbox_;
    std::shared_ptr<PermissionRequest> permission_;
    __strong AVCaptureDevice* device_{};
    __strong AVCaptureDeviceFormat* original_format_{};
    __strong AVCaptureDeviceFormat* selected_format_{};
    CMTime original_minimum_frame_duration_{};
    __strong AVCaptureSession* session_{};
    __strong AVCaptureVideoDataOutput* output_{};
    __strong NudgletLocalCameraVideoDelegate* delegate_{};
    dispatch_queue_t callback_queue_{};
    bool started_{};
};

} // namespace

OperationResult<std::unique_ptr<diagnostics::LocalDropCameraFrameSource>>
make_native_local_camera_frame_source() {
    const AVAuthorizationStatus status = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    if (status == AVAuthorizationStatusDenied || status == AVAuthorizationStatusRestricted)
        return permission_error();
    try {
        std::unique_ptr<LocalDropCameraFrameSource> source = std::make_unique<MacOsCameraFrameSource>();
        return std::move(source);
    } catch (const std::bad_alloc&) {
        return camera_error(OperationErrorCode::internal_error,
            "Memory was unavailable while preparing local camera capture.");
    }
}

} // namespace nudglet::platform
