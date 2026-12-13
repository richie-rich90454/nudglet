// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/local_drop_camera_scanner.h"

#include <memory>

namespace nudglet::platform {

// Windows, macOS, and Linux provide native live-camera sources. Other builds return an explicit
// unsupported result while retaining invitation paste and local-image scanning.
[[nodiscard]] OperationResult<std::unique_ptr<diagnostics::LocalDropCameraFrameSource>>
make_native_local_camera_frame_source();

} // namespace nudglet::platform
