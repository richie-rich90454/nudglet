// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/screen_table_tesseract_ocr.h"

#include "nudglet/platform/private_temporary_workspace.h"
#include "nudglet/platform/user_directories.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::platform {
namespace {

std::atomic<std::uint64_t> next_request_id{1U};

[[nodiscard]] std::string request_id(std::string_view operation) {
    return std::string("screen-table-").append(operation).append("-")
        .append(std::to_string(next_request_id.fetch_add(1U, std::memory_order_relaxed)));
}

[[nodiscard]] OperationError io_error(std::string message) {
    return {OperationErrorCode::io_error, std::move(message)};
}

[[nodiscard]] OperationResult<std::monostate> write_rgb24_file(
    const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes) {
#if defined(_WIN32)
    const int descriptor = _wopen(path.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY,
                                  _S_IREAD | _S_IWRITE);
#else
    const int descriptor = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
#endif
    if (descriptor < 0) return io_error("The private OCR image could not be created exclusively.");

    std::size_t offset = 0U;
    bool succeeded = true;
    while (offset < bytes.size()) {
        const auto remaining = std::min<std::size_t>(bytes.size() - offset,
                                                     static_cast<std::size_t>(INT_MAX));
#if defined(_WIN32)
        const int written = _write(descriptor, bytes.data() + offset, static_cast<unsigned int>(remaining));
#else
        const auto written = ::write(descriptor, bytes.data() + offset, remaining);
#endif
        if (written < 0) {
            if (errno == EINTR) continue;
            succeeded = false;
            break;
        }
        if (written == 0) {
            succeeded = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
#if defined(_WIN32)
    if (_close(descriptor) != 0) succeeded = false;
#else
    if (::close(descriptor) != 0) succeeded = false;
#endif
    if (!succeeded) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        return io_error("The private OCR image could not be written completely.");
    }
    return std::monostate{};
}

class ArtifactRemoval final {
  public:
    explicit ArtifactRemoval(std::filesystem::path path) : path_(std::move(path)) {}
    ~ArtifactRemoval() {
        if (path_.empty()) return;
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }
    ArtifactRemoval(const ArtifactRemoval&) = delete;
    ArtifactRemoval& operator=(const ArtifactRemoval&) = delete;

  private:
    std::filesystem::path path_;
};

} // namespace

struct ScreenTableLocalOcrProvider::Impl {
    Impl(workers::TesseractOcrWorkerClientOptions worker_options,
         std::filesystem::path data_directory, std::vector<std::string> languages,
         workers::TesseractOcrWorkerAvailability worker_availability,
         PrivateTemporaryWorkspace private_workspace)
        : client_options(worker_options), client(std::move(worker_options)),
          tessdata_directory(std::move(data_directory)),
          selected_languages(std::move(languages)), availability(std::move(worker_availability)),
          workspace(std::move(private_workspace)) {}

    [[nodiscard]] OperationResult<std::string> recognize(
        const diagnostics::ScreenTableImageView& image, diagnostics::ScreenTableRect region,
        std::size_t maximum_output_bytes, std::stop_token cancellation) {
        std::lock_guard lock(operation_mutex);
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled,
                                  "The local table OCR operation was cancelled."};
        }
        const auto crop_result = diagnostics::copy_screen_table_rgb24_crop(
            image, region, std::min(client_options.maximum_dimension,
                                    diagnostics::kScreenTableHardMaximumDimension),
            std::min(client_options.maximum_pixels, diagnostics::kScreenTableHardMaximumPixels),
            std::min(client_options.maximum_image_bytes,
                     diagnostics::kScreenTableHardMaximumImageBytes));
        if (const auto* error = std::get_if<OperationError>(&crop_result)) return *error;
        const auto& crop = std::get<diagnostics::ScreenTableRgb24Crop>(crop_result);

        auto artifact_result = workspace.allocate_file_path(TemporaryArtifactKind::opaque);
        if (const auto* error = std::get_if<OperationError>(&artifact_result)) return *error;
        const auto artifact_path = std::get<std::filesystem::path>(std::move(artifact_result));
        ArtifactRemoval remove_artifact(artifact_path);
        const auto written = write_rgb24_file(artifact_path, crop.rgb24);
        if (const auto* error = std::get_if<OperationError>(&written)) return *error;
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled,
                                  "The local table OCR operation was cancelled."};
        }

        constexpr std::uint32_t dpi = 300U;
        const diagnostics::SearchablePdfPageGeometry geometry{
            static_cast<double>(crop.width) * 72.0 / static_cast<double>(dpi),
            static_cast<double>(crop.height) * 72.0 / static_cast<double>(dpi), 0U};
        auto recognized = client.recognize_rgb24_page(
            artifact_path, crop.width, crop.height, crop.row_stride, dpi, tessdata_directory,
            geometry, selected_languages, request_id("recognize"), {}, cancellation);
        if (const auto* error = std::get_if<OperationError>(&recognized)) return *error;
        const auto& page = std::get<diagnostics::SearchablePdfOcrPage>(recognized);
        if (page.state == diagnostics::SearchablePdfOcrPageState::no_text) return std::string{};
        if (page.state != diagnostics::SearchablePdfOcrPageState::complete) {
            return OperationError{OperationErrorCode::io_error,
                                  "The local OCR worker returned an incomplete table cell."};
        }

        std::string text;
        for (const auto& block : page.blocks) {
            const std::size_t separator_bytes = text.empty() ? 0U : 1U;
            if (block.text.size() > maximum_output_bytes ||
                text.size() > maximum_output_bytes - block.text.size() ||
                separator_bytes > maximum_output_bytes - text.size() - block.text.size()) {
                return OperationError{OperationErrorCode::invalid_input,
                                      "Local OCR text exceeds the selected cell text limit."};
            }
            if (separator_bytes != 0U) text.push_back(' ');
            text.append(block.text);
        }
        return text;
    }

    workers::TesseractOcrWorkerClientOptions client_options;
    workers::TesseractOcrWorkerClient client;
    std::filesystem::path tessdata_directory;
    std::vector<std::string> selected_languages;
    workers::TesseractOcrWorkerAvailability availability;
    PrivateTemporaryWorkspace workspace;
    std::mutex operation_mutex;
};

ScreenTableLocalOcrProvider::ScreenTableLocalOcrProvider(std::shared_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

OperationResult<workers::TesseractOcrWorkerAvailability>
ScreenTableLocalOcrProvider::discover_languages(
    const std::filesystem::path& tessdata_directory,
    workers::TesseractOcrWorkerClientOptions worker, std::stop_token cancellation) {
    if (tessdata_directory.empty() || !tessdata_directory.is_absolute() ||
        tessdata_directory != tessdata_directory.lexically_normal()) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Choose an explicit local tessdata directory."};
    }
    workers::TesseractOcrWorkerClient client(std::move(worker));
    return client.list_installed_languages(tessdata_directory, request_id("languages"), cancellation);
}

OperationResult<std::shared_ptr<ScreenTableLocalOcrProvider>>
ScreenTableLocalOcrProvider::create(ScreenTableLocalOcrOptions options,
                                    std::stop_token cancellation) {
    if (options.tessdata_directory.empty() || !options.tessdata_directory.is_absolute() ||
        options.tessdata_directory != options.tessdata_directory.lexically_normal() ||
        options.selected_languages.empty() ||
        options.selected_languages.size() > workers::kTesseractOcrWorkerMaximumLanguages) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Choose an explicit local tessdata directory and supported language list."};
    }
    std::set<std::string> selected(options.selected_languages.begin(), options.selected_languages.end());
    if (selected.size() != options.selected_languages.size() ||
        std::any_of(options.selected_languages.begin(), options.selected_languages.end(), [](const auto& language) {
            return language.empty() || language.size() > workers::kTesseractOcrWorkerMaximumLanguageBytes ||
                   !std::all_of(language.begin(), language.end(), [](char character) {
                       const auto byte = static_cast<unsigned char>(character);
                       return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                              (byte >= '0' && byte <= '9') || byte == '_' || byte == '-';
                   });
        })) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Select unique, exact Tesseract language identifiers."};
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled,
                              "The local OCR configuration was cancelled."};
    }

    workers::TesseractOcrWorkerClient client(options.worker);
    auto availability_result = client.list_installed_languages(
        options.tessdata_directory, request_id("languages"), cancellation);
    if (const auto* error = std::get_if<OperationError>(&availability_result)) return *error;
    auto availability = std::get<workers::TesseractOcrWorkerAvailability>(std::move(availability_result));
    if (!availability.tessdata_directory_available) {
        return OperationError{OperationErrorCode::not_found,
                              "The selected local tessdata directory is unavailable."};
    }
    for (const auto& language : options.selected_languages) {
        if (!std::binary_search(availability.installed_languages.begin(),
                                availability.installed_languages.end(), language)) {
            return OperationError{OperationErrorCode::not_found,
                                  "At least one selected Tesseract language is not installed in that directory."};
        }
    }

    auto cache_directory = ensure_user_application_directory(ApplicationDirectoryKind::cache);
    if (const auto* error = std::get_if<OperationError>(&cache_directory)) return *error;
    auto temporary_root_result = ensure_private_directory(
        std::get<std::filesystem::path>(std::move(cache_directory)) / "ScreenTableOcr");
    if (const auto* error = std::get_if<OperationError>(&temporary_root_result)) return *error;
    const auto temporary_root = std::get<std::filesystem::path>(std::move(temporary_root_result));
    auto workspace_result = PrivateTemporaryWorkspace::create(temporary_root);
    if (const auto* error = std::get_if<OperationError>(&workspace_result)) return *error;
    auto workspace = std::get<PrivateTemporaryWorkspace>(std::move(workspace_result));
    auto implementation = std::make_shared<Impl>(options.worker, options.tessdata_directory,
        std::move(options.selected_languages), std::move(availability), std::move(workspace));
    return std::shared_ptr<ScreenTableLocalOcrProvider>(
        new ScreenTableLocalOcrProvider(std::move(implementation)));
}

const workers::TesseractOcrWorkerAvailability& ScreenTableLocalOcrProvider::availability() const noexcept {
    return impl_->availability;
}

const std::vector<std::string>& ScreenTableLocalOcrProvider::selected_languages() const noexcept {
    return impl_->selected_languages;
}

diagnostics::ScreenTableOcrCallback ScreenTableLocalOcrProvider::callback() const {
    const auto implementation = impl_;
    return [implementation](const diagnostics::ScreenTableImageView& image,
                            diagnostics::ScreenTableRect region, std::size_t maximum_output_bytes,
                            std::stop_token cancellation) {
        return implementation->recognize(image, region, maximum_output_bytes, cancellation);
    };
}

} // namespace nudglet::platform
