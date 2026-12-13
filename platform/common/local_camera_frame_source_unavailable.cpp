// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/local_camera_frame_source.h"

namespace nudglet::platform {

OperationResult<std::unique_ptr<diagnostics::LocalDropCameraFrameSource>>
make_native_local_camera_frame_source() {
    return OperationError{OperationErrorCode::unsupported,
        "Live camera QR scanning is unavailable on this platform build. Paste an invitation or scan a local QR image."};
}

} // namespace nudglet::platform
