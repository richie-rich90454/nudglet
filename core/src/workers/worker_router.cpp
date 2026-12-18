// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/worker_router.h"

#include <array>
#include <system_error>
#include <utility>

namespace nudglet::workers {
namespace {

constexpr std::array kRoutes{
    WorkerRoute{WorkerOperation::pdf_inspect_document, WorkerFamily::pdfium, "nudglet-worker-pdf",
                "--protocol-stdio-v1"},
    WorkerRoute{WorkerOperation::pdf_extract_page_text, WorkerFamily::pdfium, "nudglet-worker-pdf",
                "--protocol-stdio-v1"},
    WorkerRoute{WorkerOperation::pdf_extract_page_text_layout, WorkerFamily::pdfium, "nudglet-worker-pdf",
                "--protocol-stdio-v1"},
    WorkerRoute{WorkerOperation::pdf_render_page_rgb24, WorkerFamily::pdfium, "nudglet-worker-pdf",
                "--protocol-stdio-v1"},
    WorkerRoute{WorkerOperation::ocr_list_installed_languages, WorkerFamily::tesseract_ocr,
                "nudglet-worker-ocr", {}},
    WorkerRoute{WorkerOperation::ocr_recognize_rgb24, WorkerFamily::tesseract_ocr,
                "nudglet-worker-ocr", {}},
    WorkerRoute{WorkerOperation::face_count_rgb24, WorkerFamily::opencv_face_detection,
                "nudglet-worker-face-detection", {}},
    WorkerRoute{WorkerOperation::searchable_pdf_add_invisible_text,
                WorkerFamily::podofo_searchable_pdf, "nudglet-worker-searchable-pdf",
                "--protocol-stdio-v1"},
    WorkerRoute{WorkerOperation::archive_list_entries, WorkerFamily::archive,
                "nudglet-worker-archive", {}},
    WorkerRoute{WorkerOperation::network_public_http_hop, WorkerFamily::network,
                "nudglet-worker-network", {}},
    WorkerRoute{WorkerOperation::media_probe_streams, WorkerFamily::media,
                "nudglet-worker-media", {}},
    WorkerRoute{WorkerOperation::image_decode_rgb24, WorkerFamily::image,
                "nudglet-worker-image", {}},
    WorkerRoute{WorkerOperation::image_encode_png, WorkerFamily::image,
                "nudglet-worker-image", {}},
};

[[nodiscard]] bool valid_absolute_normalized_path(const std::filesystem::path& path) {
    return !path.empty() && path.is_absolute() && path == path.lexically_normal();
}

[[nodiscard]] bool default_regular_file_probe(const std::filesystem::path& path) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    return !error && std::filesystem::is_regular_file(status) && !std::filesystem::is_symlink(status);
}

[[nodiscard]] std::string executable_filename(std::string_view stem) {
#if defined(_WIN32)
    return std::string(stem) + ".exe";
#else
    return std::string(stem);
#endif
}

[[nodiscard]] OperationError unavailable(const WorkerRoute& route) {
    return {OperationErrorCode::unsupported,
            "The separately installed " + std::string(worker_family_name(route.family)) +
                " worker is unavailable beside the application."};
}

[[nodiscard]] OperationError missing_explicit(const WorkerRoute& route) {
    return {OperationErrorCode::not_found,
            "The explicitly selected " + std::string(worker_family_name(route.family)) + " worker was not found."};
}

} // namespace

std::optional<WorkerRoute> route_worker_operation(WorkerOperation operation) noexcept {
    for (const auto& route : kRoutes) {
        if (route.operation == operation) return route;
    }
    return std::nullopt;
}

OperationResult<WorkerLaunchTarget> resolve_worker_launch_target(
    WorkerOperation operation, const std::filesystem::path& application_executable,
    const std::filesystem::path& explicit_worker, const WorkerExecutableProbe& is_regular_file) {
    const auto route = route_worker_operation(operation);
    if (!route) {
        return OperationError{OperationErrorCode::unsupported,
                              "No worker protocol is registered for this operation."};
    }

    const auto& probe = is_regular_file;
    const auto exists = [&](const std::filesystem::path& path) {
        return probe ? probe(path) : default_regular_file_probe(path);
    };

    std::filesystem::path executable;
    if (!explicit_worker.empty()) {
        if (!valid_absolute_normalized_path(explicit_worker)) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The selected worker executable must be an absolute normalized path."};
        }
        if (!exists(explicit_worker)) return missing_explicit(*route);
        executable = explicit_worker;
    } else {
        if (!valid_absolute_normalized_path(application_executable)) return unavailable(*route);
        executable = application_executable.parent_path() / executable_filename(route->executable_stem);
        if (!exists(executable)) return unavailable(*route);
    }

    std::vector<std::string> arguments;
    if (!route->protocol_argument.empty()) arguments.emplace_back(route->protocol_argument);
    return WorkerLaunchTarget{*route, std::move(executable), std::move(arguments)};
}

std::string_view worker_family_name(WorkerFamily family) noexcept {
    switch (family) {
    case WorkerFamily::pdfium: return "PDFium";
    case WorkerFamily::tesseract_ocr: return "Tesseract OCR";
    case WorkerFamily::opencv_face_detection: return "OpenCV face-detection";
    case WorkerFamily::podofo_searchable_pdf: return "PoDoFo searchable-PDF";
    case WorkerFamily::archive: return "libarchive";
    case WorkerFamily::network: return "libcurl";
    case WorkerFamily::media: return "FFmpeg";
    case WorkerFamily::image: return "FFmpeg image";
    }
    return "unknown";
}

} // namespace nudglet::workers
