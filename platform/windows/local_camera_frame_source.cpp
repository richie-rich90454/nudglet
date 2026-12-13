// SPDX-License-Identifier: GPL-3.0-only
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "nudglet/platform/local_camera_frame_source.h"

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stop_token>
#include <utility>
#include <variant>

namespace nudglet::platform {
namespace {

using Microsoft::WRL::ComPtr;
using nudglet::diagnostics::LocalDropCameraFrame;
using nudglet::diagnostics::LocalDropCameraFrameSource;
using namespace std::chrono_literals;

[[nodiscard]] OperationError camera_error(HRESULT result) {
    if (result == E_ACCESSDENIED || result == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)) {
        return {OperationErrorCode::permission_denied,
            "Windows denied camera access. Check Settings > Privacy & security > Camera and allow desktop apps."};
    }
    if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        return {OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
    }
    if (result == MF_E_NO_CAPTURE_DEVICES_AVAILABLE) {
        return {OperationErrorCode::not_found, "Windows reported that no camera device is available."};
    }
    return {OperationErrorCode::io_error,
        "Windows could not open or read the camera. Check that the device is connected, enabled, and not in use by another application."};
}

class CameraReadCallback final : public IMFSourceReaderCallback {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID interface_id, void** object) override {
        if (object == nullptr) return E_POINTER;
        *object = nullptr;
        if (interface_id == __uuidof(IUnknown) || interface_id == __uuidof(IMFSourceReaderCallback)) {
            *object = static_cast<IMFSourceReaderCallback*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return references_.fetch_add(1U, std::memory_order_relaxed) + 1U;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = references_.fetch_sub(1U, std::memory_order_acq_rel) - 1U;
        if (remaining == 0U) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE OnReadSample(HRESULT status, DWORD, DWORD flags, LONGLONG,
                                            IMFSample* sample) override {
        std::lock_guard lock(mutex_);
        if (ready_) return E_UNEXPECTED;
        status_ = status;
        flags_ = flags;
        sample_.Reset();
        if (sample != nullptr) sample_.Reset(sample);
        ready_ = true;
        condition_.notify_all();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnFlush(DWORD) override {
        std::lock_guard lock(mutex_);
        flushed_ = true;
        condition_.notify_all();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }

    [[nodiscard]] HRESULT wait_for_sample(std::chrono::steady_clock::time_point deadline,
                                          std::stop_token cancellation, ComPtr<IMFSample>& sample,
                                          DWORD& flags) {
        std::unique_lock lock(mutex_);
        while (!ready_ && !flushed_) {
            if (cancellation.stop_requested()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
            condition_.wait_until(lock, std::min(deadline, now + 50ms));
        }
        if (cancellation.stop_requested()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        if (flushed_ && !ready_) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        const HRESULT status = status_;
        flags = flags_;
        sample = std::move(sample_);
        ready_ = false;
        return status;
    }

private:
    ~CameraReadCallback() = default;
    std::atomic<ULONG> references_{1U};
    std::mutex mutex_;
    std::condition_variable condition_;
    ComPtr<IMFSample> sample_;
    HRESULT status_{S_OK};
    DWORD flags_{};
    bool ready_{};
    bool flushed_{};
};

class MediaFoundationCameraSource final : public LocalDropCameraFrameSource {
public:
    MediaFoundationCameraSource(ComPtr<IMFMediaSource> source, ComPtr<IMFSourceReader> reader,
                                ComPtr<CameraReadCallback> callback, std::uint32_t width,
                                std::uint32_t height) noexcept
        : source_(std::move(source)), reader_(std::move(reader)), callback_(std::move(callback)),
          width_(width), height_(height) {}

    ~MediaFoundationCameraSource() override {
        if (reader_) (void)reader_->Flush(MF_SOURCE_READER_ALL_STREAMS);
        reader_.Reset();
        callback_.Reset();
        if (source_) (void)source_->Shutdown();
        source_.Reset();
        MFShutdown();
        if (com_initialized_) CoUninitialize();
    }

    void mark_com_initialized(bool initialized) noexcept { com_initialized_ = initialized; }

    [[nodiscard]] OperationResult<std::optional<LocalDropCameraFrame>> next_frame(
        std::chrono::steady_clock::time_point deadline, std::stop_token cancellation) override {
        if (cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
        if (std::chrono::steady_clock::now() >= deadline)
            return OperationError{OperationErrorCode::not_found, "The live camera scan reached its time limit."};

        for (;;) {
            if (cancellation.stop_requested())
                return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
            if (std::chrono::steady_clock::now() >= deadline)
                return OperationError{OperationErrorCode::not_found, "The live camera scan reached its time limit."};
            const HRESULT read_status = reader_->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0U,
                                                             nullptr, nullptr, nullptr, nullptr);
            if (FAILED(read_status)) return camera_error(read_status);

            ComPtr<IMFSample> sample;
            DWORD flags{};
            const HRESULT callback_status = callback_->wait_for_sample(deadline, cancellation, sample, flags);
            if (FAILED(callback_status)) return camera_error(callback_status);
            if ((flags & MF_SOURCE_READERF_ERROR) != 0U)
                return OperationError{OperationErrorCode::io_error,
                    "The camera stream reported a capture error. Check device availability and privacy settings."};
            if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0U)
                return std::optional<LocalDropCameraFrame>{};
            if ((flags & (MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED |
                          MF_SOURCE_READERF_NATIVEMEDIATYPECHANGED)) != 0U)
                return OperationError{OperationErrorCode::unsupported,
                    "The camera changed its video format during scanning. Restart the scan after selecting a stable device mode."};
            if (!sample) continue;
            return copy_frame(*sample, cancellation);
        }
    }

private:
    [[nodiscard]] OperationResult<std::optional<LocalDropCameraFrame>> copy_frame(
        IMFSample& sample, std::stop_token cancellation) const {
        if (cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
        ComPtr<IMFMediaBuffer> buffer;
        HRESULT status = sample.ConvertToContiguousBuffer(&buffer);
        if (FAILED(status)) return camera_error(status);
        const std::size_t row_bytes = static_cast<std::size_t>(width_) * 4U;
        const std::size_t source_bytes = row_bytes * height_;
        BYTE* scanline_zero{};
        LONG source_pitch{};
        ComPtr<IMF2DBuffer> buffer_2d;
        bool locked_2d = SUCCEEDED(buffer.As(&buffer_2d)) &&
                         SUCCEEDED(buffer_2d->Lock2D(&scanline_zero, &source_pitch));
        BYTE* pixels = scanline_zero;
        DWORD maximum_length{};
        DWORD current_length{};
        if (!locked_2d) {
            status = buffer->Lock(&pixels, &maximum_length, &current_length);
            if (FAILED(status)) return camera_error(status);
            source_pitch = static_cast<LONG>(row_bytes);
        }
        const auto absolute_pitch = source_pitch < 0 ? -static_cast<std::int64_t>(source_pitch)
                                                      : static_cast<std::int64_t>(source_pitch);
        const bool valid = pixels != nullptr && absolute_pitch >= static_cast<std::int64_t>(row_bytes) &&
                           (locked_2d || (current_length >= source_bytes && current_length <= maximum_length));
        if (!valid) {
            if (locked_2d) (void)buffer_2d->Unlock2D(); else (void)buffer->Unlock();
            return OperationError{OperationErrorCode::io_error,
                "Windows returned a camera frame with an invalid bounded RGB32 layout."};
        }

        LocalDropCameraFrame frame;
        frame.width = width_;
        frame.height = height_;
        frame.row_stride = static_cast<std::size_t>(width_) * 3U;
        try {
            frame.rgb24.resize(frame.row_stride * height_);
        } catch (const std::bad_alloc&) {
            if (locked_2d) (void)buffer_2d->Unlock2D(); else (void)buffer->Unlock();
            return OperationError{OperationErrorCode::internal_error,
                "Memory was unavailable for a bounded camera frame."};
        }
        for (std::uint32_t row = 0U; row < height_; ++row) {
            if (cancellation.stop_requested()) {
                if (locked_2d) (void)buffer_2d->Unlock2D(); else (void)buffer->Unlock();
                return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
            }
            const auto* source_row = pixels + static_cast<std::int64_t>(row) * source_pitch;
            auto* destination_row = frame.rgb24.data() + static_cast<std::size_t>(row) * frame.row_stride;
            for (std::uint32_t column = 0U; column < width_; ++column) {
                const std::size_t source_offset = static_cast<std::size_t>(column) * 4U;
                const std::size_t destination_offset = static_cast<std::size_t>(column) * 3U;
                destination_row[destination_offset] = source_row[source_offset + 2U];
                destination_row[destination_offset + 1U] = source_row[source_offset + 1U];
                destination_row[destination_offset + 2U] = source_row[source_offset];
            }
        }
        if (locked_2d) (void)buffer_2d->Unlock2D(); else (void)buffer->Unlock();
        if (cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
        return std::optional<LocalDropCameraFrame>{std::move(frame)};
    }

    ComPtr<IMFMediaSource> source_;
    ComPtr<IMFSourceReader> reader_;
    ComPtr<CameraReadCallback> callback_;
    std::uint32_t width_{};
    std::uint32_t height_{};
    bool com_initialized_{};
};

[[nodiscard]] OperationError init_error(HRESULT status) {
    if (status == E_ACCESSDENIED || status == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED))
        return camera_error(status);
    return {OperationErrorCode::io_error,
        "Windows Media Foundation could not initialize local camera capture."};
}

struct MediaFoundationRuntime final {
    bool com_initialized{};
    bool mf_started{};
    bool transferred{};

    ~MediaFoundationRuntime() {
        if (transferred) return;
        if (mf_started) MFShutdown();
        if (com_initialized) CoUninitialize();
    }
};

} // namespace

OperationResult<std::unique_ptr<diagnostics::LocalDropCameraFrameSource>>
make_native_local_camera_frame_source() {
    const HRESULT com_status = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com_status) && com_status != RPC_E_CHANGED_MODE) return init_error(com_status);
    MediaFoundationRuntime runtime;
    runtime.com_initialized = SUCCEEDED(com_status);
    const HRESULT mf_status = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(mf_status)) return init_error(mf_status);
    runtime.mf_started = true;

    ComPtr<IMFAttributes> device_attributes;
    HRESULT status = MFCreateAttributes(&device_attributes, 1U);
    if (SUCCEEDED(status))
        status = device_attributes->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                                            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    if (FAILED(status)) return camera_error(status);

    IMFActivate** devices{};
    UINT32 device_count{};
    status = MFEnumDeviceSources(device_attributes.Get(), &devices, &device_count);
    if (FAILED(status)) {
        if (devices != nullptr) {
            for (UINT32 index = 0U; index < device_count; ++index) {
                if (devices[index] != nullptr) devices[index]->Release();
            }
            CoTaskMemFree(devices);
        }
        return camera_error(status);
    }
    if (device_count == 0U || devices == nullptr) {
        if (devices != nullptr) CoTaskMemFree(devices);
        return camera_error(MF_E_NO_CAPTURE_DEVICES_AVAILABLE);
    }

    ComPtr<IMFMediaSource> source;
    HRESULT activation_status = MF_E_NO_CAPTURE_DEVICES_AVAILABLE;
    for (UINT32 index = 0U; index < device_count; ++index) {
        ComPtr<IMFActivate> activation;
        activation.Attach(devices[index]);
        devices[index] = nullptr;
        const HRESULT current_status = activation->ActivateObject(IID_PPV_ARGS(&source));
        if (SUCCEEDED(current_status)) {
            activation_status = S_OK;
            break;
        }
        source.Reset();
        activation_status = current_status;
    }
    for (UINT32 index = 0U; index < device_count; ++index) {
        if (devices[index] != nullptr) devices[index]->Release();
    }
    CoTaskMemFree(devices);
    if (FAILED(activation_status)) return camera_error(activation_status);

    ComPtr<CameraReadCallback> callback;
    callback.Attach(new (std::nothrow) CameraReadCallback());
    if (!callback) {
        (void)source->Shutdown();
        return OperationError{OperationErrorCode::internal_error,
            "Memory was unavailable while opening the local camera."};
    }
    ComPtr<IMFAttributes> reader_attributes;
    status = MFCreateAttributes(&reader_attributes, 2U);
    if (SUCCEEDED(status)) status = reader_attributes->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, callback.Get());
    if (SUCCEEDED(status)) status = reader_attributes->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    ComPtr<IMFSourceReader> reader;
    if (SUCCEEDED(status)) status = MFCreateSourceReaderFromMediaSource(source.Get(), reader_attributes.Get(), &reader);
    if (FAILED(status)) {
        callback.Reset();
        (void)source->Shutdown();
        return camera_error(status);
    }

    ComPtr<IMFMediaType> selected_native_type;
    std::uint32_t selected_width{};
    std::uint32_t selected_height{};
    std::uint64_t selected_pixels{};
    for (DWORD index = 0U; index < 128U; ++index) {
        ComPtr<IMFMediaType> candidate;
        status = reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, index, &candidate);
        if (status == MF_E_NO_MORE_TYPES) break;
        if (FAILED(status)) break;
        GUID major{};
        UINT64 dimensions{};
        if (FAILED(candidate->GetGUID(MF_MT_MAJOR_TYPE, &major)) || major != MFMediaType_Video ||
            FAILED(candidate->GetUINT64(MF_MT_FRAME_SIZE, &dimensions))) continue;
        const auto width = static_cast<std::uint32_t>(dimensions >> 32U);
        const auto height = static_cast<std::uint32_t>(dimensions & 0xffffffffU);
        const std::uint64_t pixels = static_cast<std::uint64_t>(width) * height;
        if (width == 0U || height == 0U || width > diagnostics::kLocalDropCameraMaximumDimension ||
            height > diagnostics::kLocalDropCameraMaximumDimension ||
            pixels > diagnostics::kLocalDropCameraMaximumPixels || pixels <= selected_pixels) continue;
        selected_native_type = candidate;
        selected_width = width;
        selected_height = height;
        selected_pixels = pixels;
    }
    if (!selected_native_type) {
        reader.Reset();
        callback.Reset();
        (void)source->Shutdown();
        return camera_error(MF_E_INVALIDMEDIATYPE);
    }

    status = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr,
                                         selected_native_type.Get());
    ComPtr<IMFMediaType> rgb_type;
    if (SUCCEEDED(status)) status = MFCreateMediaType(&rgb_type);
    if (SUCCEEDED(status)) status = selected_native_type->CopyAllItems(rgb_type.Get());
    if (SUCCEEDED(status)) status = rgb_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(status)) status = rgb_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    if (SUCCEEDED(status)) status = rgb_type->SetUINT32(MF_MT_COMPRESSED, FALSE);
    if (SUCCEEDED(status)) status = MFSetAttributeSize(rgb_type.Get(), MF_MT_FRAME_SIZE,
                                                        selected_width, selected_height);
    if (SUCCEEDED(status)) status = rgb_type->SetUINT32(MF_MT_DEFAULT_STRIDE,
                                                         selected_width * 4U);
    if (SUCCEEDED(status)) status = rgb_type->SetUINT32(MF_MT_INTERLACE_MODE,
                                                         MFVideoInterlace_Progressive);
    if (SUCCEEDED(status)) status = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                                                nullptr, rgb_type.Get());
    if (FAILED(status)) {
        reader.Reset();
        callback.Reset();
        (void)source->Shutdown();
        return camera_error(status);
    }

    std::unique_ptr<MediaFoundationCameraSource> result;
    try {
        result = std::make_unique<MediaFoundationCameraSource>(std::move(source), std::move(reader),
                                                                std::move(callback), selected_width,
                                                                selected_height);
    } catch (const std::bad_alloc&) {
        reader.Reset();
        callback.Reset();
        if (source) (void)source->Shutdown();
        return OperationError{OperationErrorCode::internal_error,
            "Memory was unavailable while opening the local camera."};
    }
    result->mark_com_initialized(runtime.com_initialized);
    runtime.transferred = true;
    std::unique_ptr<LocalCameraFrameSource> base = std::move(result);
    return std::move(base);
}

} // namespace nudglet::platform
