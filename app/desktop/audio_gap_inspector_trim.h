// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/audio_gap_inspector.h"
#include "nudglet/operation/operation_result.h"

#include <string>
#include <string_view>

namespace nudglet::desktop {

// Produces a new in-memory RIFF/WAVE byte sequence using only the core's explicit trim preview.
// The source is never changed. This helper does not write files.
[[nodiscard]] OperationResult<std::string> make_audio_gap_trimmed_wave(
    std::string_view source, const diagnostics::AudioGapInspectorReport& report);

} // namespace nudglet::desktop
