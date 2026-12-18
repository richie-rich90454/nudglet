// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::workers {

// This table only describes worker protocols and executable targets already present in the
// repository. It is not a claim that a worker was built, installed, or sandboxed by the OS.
enum class WorkerFamily {
    pdfium,
    tesseract_ocr,
    opencv_face_detection,
    podofo_searchable_pdf,
    archive,
    network,
    media,
    image
};

enum class WorkerOperation {
    pdf_inspect_document,
    pdf_extract_page_text,
    pdf_extract_page_text_layout,
    pdf_render_page_rgb24,
    ocr_list_installed_languages,
    ocr_recognize_rgb24,
    face_count_rgb24,
    searchable_pdf_add_invisible_text,
    archive_list_entries,
    network_public_http_hop,
    media_probe_streams,
    image_decode_rgb24,
    image_encode_png
};

struct WorkerRoute {
    WorkerOperation operation;
    WorkerFamily family;
    std::string_view executable_stem;
    // Optional startup argv entry required by this executable's existing protocol contract.
    std::string_view protocol_argument;
};

struct WorkerLaunchTarget {
    WorkerRoute route;
    std::filesystem::path executable;
    // Kept as argv elements for direct process creation; callers must not join this into a shell.
    std::vector<std::string> arguments;
};

using WorkerExecutableProbe = std::function<bool(const std::filesystem::path&)>;

[[nodiscard]] std::optional<WorkerRoute> route_worker_operation(WorkerOperation operation) noexcept;

// Resolve an explicit worker path or the named worker beside the current application. An absent
// sibling worker reports unsupported; an explicitly selected missing path reports not_found.
// A probe seam keeps routing coverage deterministic without launching a process or touching disk.
[[nodiscard]] OperationResult<WorkerLaunchTarget> resolve_worker_launch_target(
    WorkerOperation operation, const std::filesystem::path& application_executable,
    const std::filesystem::path& explicit_worker = {}, const WorkerExecutableProbe& is_regular_file = {});

[[nodiscard]] std::string_view worker_family_name(WorkerFamily family) noexcept;

} // namespace nudglet::workers
