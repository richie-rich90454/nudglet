// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "share_check_face_detection.h"

#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/platform/private_temporary_workspace.h"
#include "nudglet/workers/pdfium_worker_client.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace diagnostics = nudglet::diagnostics;
namespace workers = nudglet::workers;

constexpr std::size_t kMaximumFaceDetectionImages = 32U;
constexpr std::size_t kMaximumFaceDetectionPixels = diagnostics::kShareCheckMaximumImagePixels;
constexpr std::size_t kMaximumFaceDetectionImageBytes = workers::kOpenCvFaceDetectionMaximumImageBytes;
constexpr std::size_t kMaximumFaceDetectionTotalBytes = diagnostics::kShareCheckMaximumImageBytes;
constexpr std::size_t kMaximumModelPathBytes = workers::kOpenCvFaceDetectionMaximumPathBytes;
constexpr std::string_view kUnavailableGap =
    "Face detection is unavailable in this build; face coverage is incomplete.";
constexpr std::string_view kIncompleteGap =
    "Optional local face detection did not cover every selected image surface.";

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError io_error(std::string message) {
    return {OperationErrorCode::io_error, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "The local face-detection operation was cancelled."};
}

[[nodiscard]] std::string extension_ascii(const std::filesystem::path& path) {
    const auto encoded = path.extension().u8string();
    std::string extension(reinterpret_cast<const char*>(encoded.data()), encoded.size());
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
        return static_cast<char>(value >= 'A' && value <= 'Z' ? value + ('a' - 'A') : value);
    });
    return extension;
}

[[nodiscard]] bool is_pdf(const std::filesystem::path& path) { return extension_ascii(path) == ".pdf"; }

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] bool valid_cascade_path(const std::filesystem::path& path) {
    if (path.empty() || !path.is_absolute() || path != path.lexically_normal()) return false;
    const auto encoded = path_to_utf8(path);
    if (encoded.empty() || encoded.size() > kMaximumModelPathBytes || encoded.find('\0') != std::string::npos)
        return false;
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) return false;
    const auto size = std::filesystem::file_size(path, error);
    return !error && size > 0U && size <= workers::kOpenCvFaceDetectionMaximumModelBytes;
}

[[nodiscard]] OperationResult<bool> write_private_artifact(const std::filesystem::path& path,
                                                           std::span<const std::uint8_t> bytes) {
    if (path.empty() || !path.is_absolute() || bytes.empty() || bytes.size() > kMaximumFaceDetectionImageBytes)
        return invalid("The bounded private face-detection image could not be staged.");
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return io_error("A private face-detection image artifact could not be created exclusively.");
    std::size_t offset = 0U;
    bool okay = true;
    while (okay && offset < bytes.size()) {
        const DWORD amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD written{};
        okay = WriteFile(file, bytes.data() + offset, amount, &written, nullptr) != 0 && written != 0U;
        offset += written;
    }
    okay = okay && FlushFileBuffers(file) != 0;
    CloseHandle(file);
    if (!okay) {
        DeleteFileW(path.c_str());
        return io_error("A private face-detection image artifact could not be written completely.");
    }
#else
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int file = ::open(path.c_str(), flags, S_IRUSR | S_IWUSR);
    if (file < 0) return io_error("A private face-detection image artifact could not be created exclusively.");
    std::size_t offset = 0U;
    bool okay = true;
    while (okay && offset < bytes.size()) {
        const auto written = ::write(file, bytes.data() + offset,
                                     std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) okay = false;
        else offset += static_cast<std::size_t>(written);
    }
    okay = okay && ::fsync(file) == 0;
    ::close(file);
    if (!okay || offset != bytes.size()) {
        ::unlink(path.c_str());
        return io_error("A private face-detection image artifact could not be written completely.");
    }
#endif
    return true;
}

void wipe_pixels(std::vector<std::uint8_t>& pixels) noexcept {
    volatile std::uint8_t* pointer = pixels.data();
    for (std::size_t index = 0U; index < pixels.size(); ++index) pointer[index] = 0U;
}

[[nodiscard]] bool update_file_coverage(diagnostics::ShareCheckExtractionReport& report,
                                        std::size_t index, bool complete) {
    if (index >= report.files.size() || index >= report.disclosures.file_coverage.size()) return false;
    auto& summary = report.files[index];
    auto& coverage = report.disclosures.file_coverage[index];
    summary.face_analysis_complete = complete;
    coverage.face_analysis_complete = complete;
    return true;
}

[[nodiscard]] bool append_face_finding(diagnostics::ShareCheckExtractionReport& report, std::size_t file_index,
                                       std::string source_id, std::uint32_t face_count) {
    if (face_count == 0U) return true;
    if (report.disclosures.findings.size() >= diagnostics::kShareCheckMaximumFindings) return false;
    std::size_t finding_id = 0U;
    for (const auto& finding : report.disclosures.findings)
        finding_id = std::max(finding_id, finding.finding_id + 1U);
    report.disclosures.findings.push_back({finding_id, report.files[file_index].file_id,
        std::move(source_id), diagnostics::ShareCheckFindingSource::face_analysis,
        diagnostics::ShareCheckFindingCategory::face, face_count, std::nullopt, std::nullopt,
        diagnostics::ShareCheckDisposition::needs_review});
    report.disclosures.all_findings_reviewed = false;
    return true;
}

[[nodiscard]] std::string page_source_id(std::size_t file_index, std::uint32_t page_index) {
    return "face_image_" + std::to_string(file_index) + "_" + std::to_string(page_index);
}

} // namespace

OperationResult<bool> apply_local_face_detection(
    diagnostics::ShareCheckExtractionReport& report,
    std::span<const std::filesystem::path> selected_files,
    const ShareCheckFaceDetectionOptions& options,
    std::stop_token cancellation) {
    if (report.files.size() != selected_files.size() ||
        report.disclosures.file_coverage.size() != selected_files.size() ||
        selected_files.empty() || selected_files.size() > diagnostics::kShareCheckMaximumFiles ||
        !valid_cascade_path(options.cascade_file) || options.worker.executable.empty() ||
        !options.worker.executable.is_absolute() || options.private_temporary_root.empty() ||
        !options.private_temporary_root.is_absolute()) {
        return invalid("Optional local face-detection inputs or report coverage are outside supported bounds.");
    }
    if (cancellation.stop_requested()) return cancelled();

    const auto finish_report = [&]() {
        report.disclosures.finding_count = report.disclosures.findings.size();
        report.disclosures.inspection_complete = std::all_of(report.disclosures.file_coverage.begin(),
            report.disclosures.file_coverage.end(), [](const diagnostics::ShareCheckFileCoverage& coverage) {
                return coverage.metadata_complete && coverage.structure_complete && coverage.text_complete &&
                       coverage.ocr_complete && coverage.qr_analysis_complete && coverage.face_analysis_complete;
            });
        report.disclosures.all_findings_reviewed = std::all_of(report.disclosures.findings.begin(),
            report.disclosures.findings.end(), [](const diagnostics::ShareCheckFinding& finding) {
                return finding.disposition != diagnostics::ShareCheckDisposition::needs_review;
            });
    };
    auto workspace_result = platform::PrivateTemporaryWorkspace::create(options.private_temporary_root);
    if (std::holds_alternative<OperationError>(workspace_result)) {
        for (std::size_t index = 0U; index < selected_files.size(); ++index)
            static_cast<void>(update_file_coverage(report, index, false));
        report.coverage_gaps.erase(std::remove(report.coverage_gaps.begin(), report.coverage_gaps.end(), kUnavailableGap),
                                   report.coverage_gaps.end());
        report.coverage_gaps.emplace_back(kIncompleteGap);
        std::sort(report.coverage_gaps.begin(), report.coverage_gaps.end());
        report.coverage_gaps.erase(std::unique(report.coverage_gaps.begin(), report.coverage_gaps.end()),
                                   report.coverage_gaps.end());
        finish_report();
        return false;
    }
    auto workspace = std::get<platform::PrivateTemporaryWorkspace>(std::move(workspace_result));
    workers::OpenCvFaceDetectionWorkerClient detector(options.worker);
    std::size_t total_surfaces = 0U;
    std::size_t total_pixels = 0U;
    std::size_t total_bytes = 0U;
    bool all_complete = true;
    bool worker_usable = true;

    for (std::size_t file_index = 0U; file_index < selected_files.size(); ++file_index) {
        if (cancellation.stop_requested()) return cancelled();
        const auto& path = selected_files[file_index];
        bool file_complete = true;
        if (is_pdf(path)) {
            auto pdf_options = options.pdfium;
            pdf_options.maximum_input_bytes = std::min(pdf_options.maximum_input_bytes,
                                                        diagnostics::kShareCheckExtractionMaximumInputBytes);
            pdf_options.maximum_pages = static_cast<std::uint32_t>(
                std::min<std::size_t>(pdf_options.maximum_pages,
                                      diagnostics::kShareCheckExtractionMaximumPagesPerPdf));
            pdf_options.maximum_render_dimension = std::min(pdf_options.maximum_render_dimension,
                                                              workers::kOpenCvFaceDetectionMaximumDimension);
            pdf_options.maximum_render_pixels = std::min(pdf_options.maximum_render_pixels,
                                                           workers::kOpenCvFaceDetectionMaximumPixels);
            workers::PdfiumWorkerClient pdfium(std::move(pdf_options));
            auto document = pdfium.inspect_document(path, "share-face-doc-" + std::to_string(file_index), cancellation);
            if (const auto* failure = std::get_if<OperationError>(&document)) {
                if (failure->code == OperationErrorCode::cancelled || cancellation.stop_requested()) return cancelled();
                file_complete = false;
            } else {
                const auto& info = std::get<workers::PdfiumDocumentInfo>(document);
                if (info.page_count == 0U || info.page_count > diagnostics::kShareCheckExtractionMaximumPagesPerPdf ||
                    (file_index < report.files.size() && report.files[file_index].expected_units != info.page_count)) {
                    file_complete = false;
                }
                for (std::uint32_t page_index = 0U; page_index < info.page_count; ++page_index) {
                    if (cancellation.stop_requested()) return cancelled();
                    if (total_surfaces >= kMaximumFaceDetectionImages || !worker_usable) {
                        file_complete = false;
                        break;
                    }
                    ++total_surfaces;
                    auto artifact = workspace.allocate_file_path(platform::TemporaryArtifactKind::opaque);
                    if (std::holds_alternative<OperationError>(artifact)) {
                        file_complete = false;
                        break;
                    }
                    const auto artifact_path = std::get<std::filesystem::path>(std::move(artifact));
                    auto rendered = pdfium.render_page_rgb24(path, page_index, 144U, artifact_path,
                        "share-face-render-" + std::to_string(file_index) + "-" + std::to_string(page_index), cancellation);
                    if (const auto* failure = std::get_if<OperationError>(&rendered)) {
                        if (failure->code == OperationErrorCode::cancelled || cancellation.stop_requested()) return cancelled();
                        file_complete = false;
                        continue;
                    }
                    auto page = std::get<workers::PdfiumRenderedPage>(std::move(rendered));
                    const auto pixels = static_cast<std::size_t>(page.width_pixels) * page.height_pixels;
                    if (page.width_pixels == 0U || page.height_pixels == 0U || page.row_stride_bytes !=
                        static_cast<std::size_t>(page.width_pixels) * 3U || page.byte_count !=
                        static_cast<std::size_t>(page.height_pixels) * page.row_stride_bytes ||
                        page.artifact_path != artifact_path ||
                        page.byte_count > kMaximumFaceDetectionImageBytes ||
                        page.byte_count > kMaximumFaceDetectionTotalBytes -
                            std::min(total_bytes, kMaximumFaceDetectionTotalBytes) ||
                        pixels > kMaximumFaceDetectionPixels - std::min(total_pixels, kMaximumFaceDetectionPixels)) {
                        file_complete = false;
                        continue;
                    }
                    total_pixels += pixels;
                    total_bytes += page.byte_count;
                    auto counted = detector.detect_faces_rgb24(page.artifact_path, page.width_pixels, page.height_pixels,
                        page.row_stride_bytes, options.cascade_file,
                        "share-face-count-" + std::to_string(file_index) + "-" + std::to_string(page_index), cancellation);
                    if (const auto* failure = std::get_if<OperationError>(&counted)) {
                        if (failure->code == OperationErrorCode::cancelled || cancellation.stop_requested()) return cancelled();
                        file_complete = false;
                        if (failure->code == OperationErrorCode::not_found || failure->code == OperationErrorCode::unsupported ||
                            failure->code == OperationErrorCode::permission_denied || failure->code == OperationErrorCode::io_error)
                            worker_usable = false;
                        continue;
                    }
                    const auto& count = std::get<workers::OpenCvFaceDetectionResult>(counted);
                    if (!count.complete) file_complete = false;
                    if (!append_face_finding(report, file_index, page_source_id(file_index, page_index), count.face_count))
                        file_complete = false;
                }
                if (info.page_count > kMaximumFaceDetectionImages - std::min(total_surfaces, kMaximumFaceDetectionImages))
                    file_complete = false;
            }
        } else {
            if (total_surfaces >= kMaximumFaceDetectionImages || !worker_usable) {
                file_complete = false;
            } else {
                ++total_surfaces;
                diagnostics::RasterImageDecodeOptions decode_options;
                decode_options.maximum_input_bytes = diagnostics::kRasterImageDecoderMaximumInputBytes;
                decode_options.maximum_pixels = workers::kOpenCvFaceDetectionMaximumPixels;
                decode_options.maximum_dimension = workers::kOpenCvFaceDetectionMaximumDimension;
                decode_options.maximum_output_bytes = workers::kOpenCvFaceDetectionMaximumImageBytes;
                auto decoded = diagnostics::decode_raster_image_file(path, decode_options, cancellation);
                if (const auto* failure = std::get_if<OperationError>(&decoded)) {
                    if (failure->code == OperationErrorCode::cancelled || cancellation.stop_requested()) return cancelled();
                    file_complete = false;
                } else {
                    auto image = std::get<diagnostics::DecodedRasterImage>(std::move(decoded));
                    const auto pixels = static_cast<std::size_t>(image.width) * image.height;
                    if (image.row_stride != static_cast<std::size_t>(image.width) * 3U || image.rgb24.empty() ||
                        pixels > kMaximumFaceDetectionPixels - std::min(total_pixels, kMaximumFaceDetectionPixels) ||
                        image.rgb24.size() > kMaximumFaceDetectionTotalBytes -
                            std::min(total_bytes, kMaximumFaceDetectionTotalBytes) ||
                        image.rgb24.size() > kMaximumFaceDetectionImageBytes) {
                        wipe_pixels(image.rgb24);
                        file_complete = false;
                    } else {
                        total_pixels += pixels;
                        total_bytes += image.rgb24.size();
                        auto artifact = workspace.allocate_file_path(platform::TemporaryArtifactKind::opaque);
                        if (std::holds_alternative<OperationError>(artifact)) {
                            wipe_pixels(image.rgb24);
                            file_complete = false;
                        } else {
                            const auto artifact_path = std::get<std::filesystem::path>(std::move(artifact));
                            auto staged = write_private_artifact(artifact_path, image.rgb24);
                            wipe_pixels(image.rgb24);
                            if (std::holds_alternative<OperationError>(staged)) {
                                file_complete = false;
                            } else {
                                auto counted = detector.detect_faces_rgb24(artifact_path, image.width, image.height,
                                    image.row_stride, options.cascade_file,
                                    "share-face-count-" + std::to_string(file_index) + "-0", cancellation);
                                if (const auto* failure = std::get_if<OperationError>(&counted)) {
                                    if (failure->code == OperationErrorCode::cancelled || cancellation.stop_requested()) return cancelled();
                                    file_complete = false;
                                    worker_usable = failure->code != OperationErrorCode::not_found &&
                                                    failure->code != OperationErrorCode::unsupported &&
                                                    failure->code != OperationErrorCode::permission_denied &&
                                                    failure->code != OperationErrorCode::io_error;
                                } else {
                                    const auto& count = std::get<workers::OpenCvFaceDetectionResult>(counted);
                                    if (!count.complete) file_complete = false;
                                    if (!append_face_finding(report, file_index, page_source_id(file_index, 0U), count.face_count))
                                        file_complete = false;
                                }
                            }
                        }
                    }
                }
            }
        }
        static_cast<void>(update_file_coverage(report, file_index, file_complete));
        all_complete = all_complete && file_complete;
    }

    report.coverage_gaps.erase(std::remove(report.coverage_gaps.begin(), report.coverage_gaps.end(), kUnavailableGap),
                               report.coverage_gaps.end());
    if (!all_complete) report.coverage_gaps.emplace_back(kIncompleteGap);
    std::sort(report.coverage_gaps.begin(), report.coverage_gaps.end());
    report.coverage_gaps.erase(std::unique(report.coverage_gaps.begin(), report.coverage_gaps.end()),
                               report.coverage_gaps.end());
    finish_report();
    return all_complete;
}

} // namespace nudglet::desktop
