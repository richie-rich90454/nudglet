// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/scroll_capture_provider.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <limits>
#include <memory>
#include <type_traits>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::platform {
namespace {

OperationError win_error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

std::string utf8_from_wide(std::wstring_view value) {
    if (value.empty()) return {};
    const int required = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                                             static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (required <= 0) return "Windows display";
    std::string result(static_cast<std::size_t>(required), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
                            result.data(), required, nullptr, nullptr) != required) {
        return "Windows display";
    }
    return result;
}

struct MonitorCollection {
    std::vector<ScrollCaptureDisplay> displays;
    bool failed{};
};

BOOL CALLBACK collect_monitor(HMONITOR monitor, HDC, LPRECT, LPARAM user_data) {
    auto& collection = *reinterpret_cast<MonitorCollection*>(user_data);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, reinterpret_cast<LPMONITORINFO>(&info))) {
        collection.failed = true;
        return FALSE;
    }
    const auto width = static_cast<std::int64_t>(info.rcMonitor.right) - info.rcMonitor.left;
    const auto height = static_cast<std::int64_t>(info.rcMonitor.bottom) - info.rcMonitor.top;
    if (width <= 0 || height <= 0 || width > std::numeric_limits<std::uint32_t>::max() ||
        height > std::numeric_limits<std::uint32_t>::max()) {
        collection.failed = true;
        return FALSE;
    }
    const std::wstring_view device_name(info.szDevice);
    collection.displays.push_back({utf8_from_wide(device_name), utf8_from_wide(device_name),
                                   info.rcMonitor.left, info.rcMonitor.top,
                                   static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
                                   (info.dwFlags & MONITORINFOF_PRIMARY) != 0U});
    return TRUE;
}

OperationResult<std::vector<ScrollCaptureDisplay>> enumerate_displays() {
    MonitorCollection collection;
    if (!EnumDisplayMonitors(nullptr, nullptr, collect_monitor,
                             reinterpret_cast<LPARAM>(&collection)) || collection.failed) {
        return win_error(OperationErrorCode::io_error, "Windows could not enumerate the local displays.");
    }
    if (collection.displays.empty()) {
        return win_error(OperationErrorCode::unsupported, "No active Windows display is available.");
    }
    std::stable_sort(collection.displays.begin(), collection.displays.end(), [](const auto& left, const auto& right) {
        return left.primary && !right.primary;
    });
    return std::move(collection.displays);
}

OperationResult<void*> require_interactive_default_desktop() {
    using DesktopHandle = std::unique_ptr<std::remove_pointer_t<HDESK>, decltype(&CloseDesktop)>;
    DesktopHandle desktop(OpenInputDesktop(0U, FALSE, DESKTOP_READOBJECTS), &CloseDesktop);
    if (!desktop) {
        return win_error(OperationErrorCode::unsupported,
                         "Screen capture requires an interactive Windows desktop session. Services and locked sessions are unsupported.");
    }
    DWORD bytes_needed{};
    (void)GetUserObjectInformationW(desktop.get(), UOI_NAME, nullptr, 0U, &bytes_needed);
    if (bytes_needed == 0U || bytes_needed > 4096U) {
        return win_error(OperationErrorCode::unsupported,
                         "Windows did not expose a capturable interactive desktop session.");
    }
    std::wstring name(bytes_needed / sizeof(wchar_t), L'\0');
    if (!GetUserObjectInformationW(desktop.get(), UOI_NAME, name.data(), bytes_needed, &bytes_needed)) {
        return win_error(OperationErrorCode::io_error,
                         "Windows could not identify the active desktop before screen capture.");
    }
    while (!name.empty() && name.back() == L'\0') name.pop_back();
    if (name != L"Default") {
        return win_error(OperationErrorCode::unsupported,
                         "Screen capture is disabled on the Windows secure or sign-in desktop.");
    }
    return desktop.release();
}

class WindowsScrollCaptureBackend final : public NativeScrollCaptureBackend {
public:
    OperationResult<std::vector<ScrollCaptureDisplay>> list_displays() override {
        return enumerate_displays();
    }

    OperationResult<diagnostics::OwnedScrollCaptureFrame>
    capture_display(std::string_view display_id, std::stop_token cancellation) override {
        using namespace diagnostics;
        if (cancellation.stop_requested()) {
            return win_error(OperationErrorCode::cancelled, "Screen capture was cancelled.");
        }

        auto desktop_result = require_interactive_default_desktop();
        if (auto* error = std::get_if<OperationError>(&desktop_result)) return *error;
        using DesktopHandle = std::unique_ptr<std::remove_pointer_t<HDESK>, decltype(&CloseDesktop)>;
        DesktopHandle desktop(static_cast<HDESK>(std::get<void*>(desktop_result)), &CloseDesktop);
        (void)desktop;

        auto displays_result = enumerate_displays();
        if (auto* error = std::get_if<OperationError>(&displays_result)) return *error;
        auto displays = std::get<std::vector<ScrollCaptureDisplay>>(std::move(displays_result));
        const auto found = std::find_if(displays.begin(), displays.end(), [&](const auto& display) {
            return display.id == display_id;
        });
        if (found == displays.end()) {
            return win_error(OperationErrorCode::not_found,
                             "The selected Windows display is no longer available.");
        }
        if (found->width > kScrollStitcherMaximumFrameDimension ||
            found->height > kScrollStitcherMaximumFrameDimension ||
            static_cast<std::uint64_t>(found->width) * found->height > kScrollStitcherMaximumFramePixels) {
            return win_error(OperationErrorCode::invalid_input,
                             "The selected Windows display exceeds the scrolling capture frame limits.");
        }
        if (cancellation.stop_requested()) {
            return win_error(OperationErrorCode::cancelled, "Screen capture was cancelled.");
        }

        HDC screen_dc = GetDC(nullptr);
        if (screen_dc == nullptr) {
            return win_error(OperationErrorCode::io_error, "Windows could not open the local desktop for capture.");
        }
        struct ScreenDcGuard {
            HDC dc;
            ~ScreenDcGuard() { if (dc != nullptr) ReleaseDC(nullptr, dc); }
        } screen_guard{screen_dc};

        HDC memory_dc = CreateCompatibleDC(screen_dc);
        if (memory_dc == nullptr) {
            return win_error(OperationErrorCode::io_error, "Windows could not allocate a capture context.");
        }
        struct MemoryDcGuard {
            HDC dc;
            ~MemoryDcGuard() { if (dc != nullptr) DeleteDC(dc); }
        } memory_guard{memory_dc};

        BITMAPINFO bitmap_info{};
        bitmap_info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bitmap_info.bmiHeader.biWidth = static_cast<LONG>(found->width);
        bitmap_info.bmiHeader.biHeight = -static_cast<LONG>(found->height);
        bitmap_info.bmiHeader.biPlanes = 1;
        bitmap_info.bmiHeader.biBitCount = 32;
        bitmap_info.bmiHeader.biCompression = BI_RGB;
        void* dib_pixels{};
        HBITMAP bitmap = CreateDIBSection(screen_dc, &bitmap_info, DIB_RGB_COLORS, &dib_pixels, nullptr, 0U);
        if (bitmap == nullptr || dib_pixels == nullptr) {
            if (bitmap != nullptr) DeleteObject(bitmap);
            return win_error(OperationErrorCode::io_error, "Windows could not allocate the bounded capture frame.");
        }
        struct BitmapGuard {
            HBITMAP bitmap;
            ~BitmapGuard() { if (bitmap != nullptr) DeleteObject(bitmap); }
        } bitmap_guard{bitmap};
        HGDIOBJ previous_bitmap = SelectObject(memory_dc, bitmap);
        if (previous_bitmap == nullptr || previous_bitmap == HGDI_ERROR) {
            return win_error(OperationErrorCode::io_error, "Windows could not select the capture frame buffer.");
        }
        struct SelectionGuard {
            HDC dc;
            HGDIOBJ previous;
            ~SelectionGuard() { if (previous != nullptr && previous != HGDI_ERROR) SelectObject(dc, previous); }
        } selection_guard{memory_dc, previous_bitmap};

        if (!BitBlt(memory_dc, 0, 0, static_cast<int>(found->width), static_cast<int>(found->height), screen_dc,
                    found->x, found->y, SRCCOPY | CAPTUREBLT) || !GdiFlush()) {
            return win_error(OperationErrorCode::io_error,
                             "Windows could not copy pixels from the selected display.");
        }
        if (cancellation.stop_requested()) {
            return win_error(OperationErrorCode::cancelled, "Screen capture was cancelled.");
        }

        OwnedScrollCaptureFrame frame;
        frame.width = found->width;
        frame.height = found->height;
        frame.row_stride = static_cast<std::size_t>(frame.width) * 4U;
        frame.pixel_format = ScrollCapturePixelFormat::rgba32;
        frame.pixels.resize(frame.row_stride * frame.height);
        const auto* source = static_cast<const std::uint8_t*>(dib_pixels);
        for (std::uint32_t row = 0U; row < frame.height; ++row) {
            if (cancellation.stop_requested()) {
                return win_error(OperationErrorCode::cancelled, "Screen capture was cancelled.");
            }
            const auto row_offset = static_cast<std::size_t>(row) * frame.row_stride;
            for (std::uint32_t column = 0U; column < frame.width; ++column) {
                const auto offset = row_offset + static_cast<std::size_t>(column) * 4U;
                frame.pixels[offset] = source[offset + 2U];
                frame.pixels[offset + 1U] = source[offset + 1U];
                frame.pixels[offset + 2U] = source[offset];
                frame.pixels[offset + 3U] = 255U;
            }
        }
        return frame;
    }
};

} // namespace

std::unique_ptr<NativeScrollCaptureBackend> make_native_scroll_capture_backend() {
    return std::make_unique<WindowsScrollCaptureBackend>();
}

} // namespace nudglet::platform
