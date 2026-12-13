// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/video_frame_extractor.h"

namespace nudglet::diagnostics {

// Creates a software FFmpeg demux/decode backend for local video files. The backend returns
// packed RGB24 frames and is intended to be passed to extract_video_frames(). Container and codec
// availability depends on the linked FFmpeg build configuration.
[[nodiscard]] VideoFrameDecoder make_ffmpeg_video_frame_decoder();

} // namespace nudglet::diagnostics
