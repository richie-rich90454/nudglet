// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "media_metadata_privacy_cleaner_workspace.h"

#include "nudglet/diagnostics/media_metadata_privacy_cleaner.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

namespace metadata = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kPageSize = 32U;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kMaximumRenderedBytes = 256U << 10U;

enum class WorkKind { inspect, preview, export_copy };
enum class Action { choose_and_inspect, prepare_preview, export_copy, cancel, previous_page, next_page };
enum class PrivacyCategory : std::size_t {
    location = 0U,
    device,
    software,
    timestamps,
    comments,
    other,
    count
};

struct ActionContext { void* owner{}; Action action{}; };

struct Completion {
    WorkKind kind{WorkKind::inspect};
    std::optional<metadata::MediaMetadataPrivacyCleanerReport> report;
    std::shared_ptr<const std::string> source_bytes;
    std::optional<nudglet::OperationError> error;
    std::string status;
    std::size_t verified_output_bytes{};
};

struct CategoryDescriptor {
    PrivacyCategory category;
    std::uint32_t bit;
    const char* label;
};

constexpr std::array<CategoryDescriptor, static_cast<std::size_t>(PrivacyCategory::count)> kCategories{{
    {PrivacyCategory::location, static_cast<std::uint32_t>(metadata::MetadataPrivacyCategory::location), "Location"},
    {PrivacyCategory::device, static_cast<std::uint32_t>(metadata::MetadataPrivacyCategory::device), "Capture device"},
    {PrivacyCategory::software, static_cast<std::uint32_t>(metadata::MetadataPrivacyCategory::recording_software), "Recording software"},
    {PrivacyCategory::timestamps, static_cast<std::uint32_t>(metadata::MetadataPrivacyCategory::timestamps), "Timestamps"},
    {PrivacyCategory::comments, static_cast<std::uint32_t>(metadata::MetadataPrivacyCategory::embedded_comments), "Embedded comments"},
    {PrivacyCategory::other, static_cast<std::uint32_t>(metadata::MetadataPrivacyCategory::other_metadata), "Other metadata (broad)"},
}};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

[[nodiscard]] bool parse_limit(const Fl_Input& input, std::size_t& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::size_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed == 0U ||
        parsed > metadata::kMediaMetadataPrivacyCleanerMaximumInputBytes) return false;
    value = parsed;
    return true;
}

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::variant<std::string, nudglet::OperationError>
read_bounded_image(const std::filesystem::path& path, std::size_t maximum_bytes,
                   std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "Image inspection was cancelled.");
    }
    if (is_remote_path(path)) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Network locations are not opened by this workspace.");
    }
    std::error_code file_error;
    const auto link_status = std::filesystem::symlink_status(path, file_error);
    if (file_error || std::filesystem::is_symlink(link_status) ||
        !std::filesystem::is_regular_file(link_status)) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Choose a regular local image file, not a link or directory.");
    }
    const auto expected_size = std::filesystem::file_size(path, file_error);
    if (file_error) {
        return make_error(file_error == std::errc::permission_denied
                              ? nudglet::OperationErrorCode::permission_denied
                              : nudglet::OperationErrorCode::io_error,
                          "The selected local image could not be inspected.");
    }
    if (expected_size == 0U || expected_size > maximum_bytes ||
        expected_size > metadata::kMediaMetadataPrivacyCleanerMaximumInputBytes) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The image is empty or exceeds the configured input byte limit.");
    }

    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The selected local image could not be opened for reading.");
    }
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(expected_size));
    std::array<char, kReadChunkBytes> buffer{};
    while (true) {
        if (cancellation.stop_requested()) {
            return make_error(nudglet::OperationErrorCode::cancelled, "Image inspection was cancelled.");
        }
        const auto remaining = maximum_bytes - bytes.size();
        const auto request = std::min(buffer.size(), remaining + (remaining < buffer.size() ? 1U : 0U));
        if (request == 0U) break;
        input.read(buffer.data(), static_cast<std::streamsize>(request));
        const auto count = input.gcount();
        if (count > 0) {
            const auto amount = static_cast<std::size_t>(count);
            if (amount > remaining) {
                return make_error(nudglet::OperationErrorCode::invalid_input,
                                  "The image grew beyond the configured byte limit while it was read.");
            }
            bytes.append(buffer.data(), amount);
        }
        if (input.bad() || (input.fail() && !input.eof())) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "The selected local image could not be read completely.");
        }
        if (input.eof()) break;
    }
    if (bytes.size() != static_cast<std::size_t>(expected_size)) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The selected image changed while it was being read.");
    }
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "Image inspection was cancelled.");
    }
    return bytes;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_image_file(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a local JPEG or PNG image");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("JPEG and PNG images\t*.{jpg,jpeg,png}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The native file picker could not be opened.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string selected(filename);
    if (selected.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the supported path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a file path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path>
choose_output_file(const std::filesystem::path& source_path, metadata::MetadataMediaFormat format,
                   std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a new output image path");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    const bool png = format == metadata::MetadataMediaFormat::png;
    chooser.filter(png ? "PNG images\t*.png\nAll files\t*" : "JPEG images\t*.{jpg,jpeg}\nAll files\t*");
    chooser.preset_file(png ? "cleaned-copy.png" : "cleaned-copy.jpg");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The native save picker could not be opened.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string selected(filename);
    if (selected.size() > kMaximumPathBytes) {
        error = "The output path exceeds the supported path limit.";
        return std::nullopt;
    }
    try {
        const auto output_path = std::filesystem::u8path(selected);
        if (output_path.empty() || output_path.filename().empty()) {
            error = "Choose an output path with a filename.";
            return std::nullopt;
        }
        if (is_remote_path(output_path)) {
            error = "Network locations are not used for image output.";
            return std::nullopt;
        }
        std::error_code fs_error;
        const auto source_canonical = std::filesystem::weakly_canonical(source_path, fs_error);
        if (fs_error) {
            error = "The selected source path could not be checked for output conflicts.";
            return std::nullopt;
        }
        const auto output_canonical = std::filesystem::weakly_canonical(output_path, fs_error);
        if (fs_error) {
            error = "The selected output path could not be checked.";
            return std::nullopt;
        }
        if (source_canonical == output_canonical) {
            error = "Choose a different output path. The source image is never replaced.";
            return std::nullopt;
        }
        auto extension = output_path.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
            return static_cast<char>(value >= static_cast<unsigned char>('A') &&
                                     value <= static_cast<unsigned char>('Z')
                                         ? value + static_cast<unsigned char>('a' - 'A') : value);
        });
        const bool matching_extension = png ? extension == ".png"
                                             : extension == ".jpg" || extension == ".jpeg";
        if (!matching_extension) {
            error = png ? "Choose a .png output filename for this PNG image."
                        : "Choose a .jpg or .jpeg output filename for this JPEG image.";
            return std::nullopt;
        }
        const bool exists = std::filesystem::exists(output_path, fs_error);
        if (fs_error) {
            error = "The selected output location could not be checked.";
            return std::nullopt;
        }
        if (exists) {
            error = "That output already exists. Choose a new filename; existing files are never replaced.";
            return std::nullopt;
        }
        const auto parent = output_path.has_parent_path() ? output_path.parent_path()
                                                          : std::filesystem::current_path(fs_error);
        if (fs_error || !std::filesystem::is_directory(parent, fs_error) || fs_error) {
            error = "Choose an output folder that already exists.";
            return std::nullopt;
        }
        return output_path;
    } catch (const std::exception&) {
        error = "The output path could not be represented safely.";
        return std::nullopt;
    }
}

[[nodiscard]] bool write_all(int descriptor, const std::byte* bytes, std::size_t size,
                             std::stop_token cancellation, std::string& error) {
    std::size_t offset{};
    while (offset < size) {
        if (cancellation.stop_requested()) {
            error = "Export was cancelled before a new image was published.";
            return false;
        }
        const auto request = std::min<std::size_t>(size - offset, 64U << 10U);
#if defined(_WIN32)
        const int written = _write(descriptor, bytes + offset, static_cast<unsigned int>(request));
        if (written <= 0) {
#else
        const auto written = ::write(descriptor, bytes + offset, request);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
#endif
            error = "The cleaned image could not be fully written.";
            return false;
        }
        offset += static_cast<std::size_t>(written);
    }
    return true;
}

[[nodiscard]] bool publish_new_image(const std::filesystem::path& destination,
                                     const std::vector<std::byte>& bytes,
                                     std::stop_token cancellation,
                                     std::size_t& verified_bytes,
                                     std::string& error) {
    static std::atomic<std::uint64_t> sequence{0U};
    const auto parent = destination.has_parent_path() ? destination.parent_path()
                                                       : std::filesystem::current_path();
    std::filesystem::path temporary;
    int descriptor = -1;
    for (unsigned int attempt = 0U; attempt < 16U; ++attempt) {
        const auto stamp = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const auto suffix = std::to_string(stamp) + "-" +
            std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed));
#if defined(_WIN32)
        temporary = parent / (L".nudglet-" + std::wstring(suffix.begin(), suffix.end()) + L".tmp");
        descriptor = _wopen(temporary.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY,
                           _S_IREAD | _S_IWRITE);
#else
        temporary = parent / (".nudglet-" + suffix + ".tmp");
        descriptor = ::open(temporary.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
#endif
        if (descriptor >= 0 || errno != EEXIST) break;
    }
    if (descriptor < 0) {
        error = errno == EEXIST ? "A private temporary output could not be reserved."
                                : "The new output image could not be created.";
        return false;
    }

    bool write_ok = write_all(descriptor, bytes.data(), bytes.size(), cancellation, error);
    if (write_ok) {
#if defined(_WIN32)
        if (_commit(descriptor) != 0) {
#else
        if (::fsync(descriptor) != 0) {
#endif
            write_ok = false;
            error = "The cleaned image could not be flushed to storage.";
        }
    }
#if defined(_WIN32)
    const int close_result = _close(descriptor);
#else
    const int close_result = ::close(descriptor);
#endif
    if (write_ok && close_result != 0) {
        write_ok = false;
        error = "The cleaned image could not be closed safely.";
    }
    if (cancellation.stop_requested()) {
        write_ok = false;
        error = "Export was cancelled before a new image was published.";
    }
    if (!write_ok) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return false;
    }

#if defined(_WIN32)
    // Without MOVEFILE_REPLACE_EXISTING, publication fails if another file appeared at the
    // destination after the save dialog's preflight check.
    if (!MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        error = code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
            ? "That output appeared during export. Existing files are never replaced."
            : "The cleaned image could not be published to the selected output location.";
        return false;
    }
#else
    // link() is an atomic create-if-absent operation. It cannot replace a path created after
    // the preflight check, unlike rename().
    if (::link(temporary.c_str(), destination.c_str()) != 0) {
        const int code = errno;
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        error = code == EEXIST ? "That output appeared during export. Existing files are never replaced."
                               : "The cleaned image could not be published to the selected output location.";
        return false;
    }
    if (::unlink(temporary.c_str()) != 0) {
        // The destination is already safely published; a temporary hard link may remain.
        error = "The output was published, but a temporary link could not be removed.";
    }
#endif

    std::error_code size_error;
    const auto actual_size = std::filesystem::file_size(destination, size_error);
    if (size_error || actual_size != bytes.size()) {
        error = "The new output was created but its final byte count could not be verified.";
        return false;
    }
    verified_bytes = static_cast<std::size_t>(actual_size);
    if (cancellation.stop_requested()) {
        error = "The output was published and size-verified before cancellation was requested.";
    }
    return true;
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 20, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(12);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 33, text);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] std::string category_names(std::uint32_t mask) {
    std::string text;
    for (const auto& category : kCategories) {
        if ((mask & category.bit) == 0U) continue;
        if (!text.empty()) text.append(", ");
        text.append(category.label);
    }
    return text.empty() ? "Unclassified" : text;
}

[[nodiscard]] metadata::MetadataRemovalSelection selected_categories(
    const std::array<Fl_Check_Button*, static_cast<std::size_t>(PrivacyCategory::count)>& controls) {
    metadata::MetadataRemovalSelection selection;
    selection.location = controls[static_cast<std::size_t>(PrivacyCategory::location)]->value() != 0;
    selection.device = controls[static_cast<std::size_t>(PrivacyCategory::device)]->value() != 0;
    selection.recording_software = controls[static_cast<std::size_t>(PrivacyCategory::software)]->value() != 0;
    selection.timestamps = controls[static_cast<std::size_t>(PrivacyCategory::timestamps)]->value() != 0;
    selection.embedded_comments = controls[static_cast<std::size_t>(PrivacyCategory::comments)]->value() != 0;
    selection.other_metadata = controls[static_cast<std::size_t>(PrivacyCategory::other)]->value() != 0;
    return selection;
}

[[nodiscard]] bool has_selection(const metadata::MetadataRemovalSelection& selection) noexcept {
    return selection.location || selection.device || selection.recording_software || selection.timestamps ||
           selection.embedded_comments || selection.other_metadata;
}

[[nodiscard]] std::string mask_name(const metadata::MediaMetadataFinding& finding) {
    return category_names(finding.possible_category_mask);
}

} // namespace

class MediaMetadataPrivacyCleanerWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
        build_page();
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        parent_tabs_->remove(page_);
        delete page_;
    }

private:
    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_completion();
        Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->handle_action(context->action);
        }
    }

    static void selection_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) self->invalidate_preview();
    }

    static void item_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_item();
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 20;
        const int full = std::max(120, width - 40);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Metadata Privacy Cleaner");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 23, full, 50,
            "Inspect and selectively remove metadata from local JPEG and PNG files. Findings show fixed block labels and possible categories only; no metadata values are displayed. Pixels are preserved opaquely and are not decoded.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        choose_button_ = make_button(left, y + 78, 190, "Choose JPEG/PNG and inspect", true);
        cancel_button_ = make_button(left + 200, y + 78, 92, "Cancel");
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 305, y + 78, std::max(100, full - 305), 34,
                             "Choose a local JPEG or PNG image.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        make_caption(left, y + 119, 190, "Input limit (maximum 32 MiB)");
        input_limit_ = new Fl_Input(left, y + 141, 190, 26);
        const auto default_limit = std::to_string(metadata::kMediaMetadataPrivacyCleanerMaximumInputBytes);
        input_limit_->value(default_limit.c_str());
        input_limit_->maximum_size(16);

        make_caption(left, y + 174, full, "Choose categories to remove, then prepare a preview");
        constexpr int checkbox_width = 205;
        constexpr int checkbox_gap = 10;
        for (std::size_t index = 0U; index < categories_.size(); ++index) {
            const int column = static_cast<int>(index % 3U);
            const int row = static_cast<int>(index / 3U);
            const int checkbox_x = left + column * (checkbox_width + checkbox_gap);
            const int checkbox_y = y + 197 + row * 27;
            categories_[index] = new Fl_Check_Button(checkbox_x, checkbox_y, checkbox_width, 25,
                                                      kCategories[index].label);
            categories_[index]->labelsize(12);
            categories_[index]->callback(selection_callback, this);
        }

        auto* caution = new Fl_Box(left, y + 250, full, 39,
            "Metadata blocks are removed whole when a selected category may be present. Other metadata includes technical profiles; removing color or resolution profiles can change how viewers display the image.");
        caution->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        caution->labelsize(11);
        caution->labelcolor(fl_rgb_color(100U, 75U, 45U));

        preview_button_ = make_button(left, y + 291, 174, "Prepare removal preview", true);
        preview_button_->deactivate();
        export_button_ = make_button(left + 184, y + 291, 156, "Export new image");
        export_button_->deactivate();

        summary_ = new Fl_Box(left + 350, y + 291, std::max(100, full - 350), 36,
            "Inspect an image to review detected metadata categories.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(11);

        make_caption(left, y + 333, full, "Redacted metadata block review");
        items_ = new Fl_Hold_Browser(left, y + 356, full, std::max(72, height - 475));
        items_->textsize(12);
        items_->callback(item_callback, this);

        previous_button_ = make_button(left, y + height - 105, 120, "Previous page");
        next_button_ = make_button(left + 130, y + height - 105, 120, "Next page");
        previous_button_->deactivate();
        next_button_->deactivate();
        page_status_ = new Fl_Box(left + 263, y + height - 105, std::max(100, full - 263), 33,
                                  "No metadata findings to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(11);

        detail_ = new Fl_Box(left, y + height - 66, full, 52,
            "No metadata values, source path, or file contents are shown here.");
        detail_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        detail_->labelsize(11);

        bind(choose_button_, Action::choose_and_inspect, 0U);
        bind(preview_button_, Action::prepare_preview, 1U);
        bind(export_button_, Action::export_copy, 2U);
        bind(cancel_button_, Action::cancel, 3U);
        bind(previous_button_, Action::previous_page, 4U);
        bind(next_button_, Action::next_page, 5U);
        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view text) {
        const auto bounded = text.substr(0U, 1024U);
        status_->copy_label(std::string(bounded).c_str());
    }

    void invalidate_preview() {
        if (!preview_report_) return;
        preview_report_.reset();
        preview_bytes_.reset();
        page_index_ = 0U;
        preview_button_->activate();
        export_button_->deactivate();
        const auto summary = inspection_report_ ? inspection_summary(*inspection_report_)
                                                : "Prepare a removal preview to see the selected output.";
        summary_->copy_label(summary.c_str());
        render_page();
        set_status("Category selection changed. Prepare a new preview before exporting.");
    }

    [[nodiscard]] bool read_input_limit(std::size_t& limit) {
        if (!parse_limit(*input_limit_, limit)) {
            set_status("Enter a positive input limit up to 32 MiB.");
            return false;
        }
        return true;
    }

    void choose_and_inspect() {
        if (busy_) return;
        std::string error;
        const auto selected = choose_image_file(error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!selected) return;
        std::size_t maximum_bytes{};
        if (!read_input_limit(maximum_bytes)) return;
        source_path_ = *selected;
        source_bytes_.reset();
        inspection_report_.reset();
        preview_report_.reset();
        preview_bytes_.reset();
        for (auto* control : categories_) control->value(0);
        page_index_ = 0U;
        items_->clear();
        summary_->copy_label("Inspecting selected image structure without applying removals.");
        detail_->copy_label("Metadata values and the selected path are not displayed.");
        export_button_->deactivate();
        preview_button_->deactivate();
        set_status("Inspecting locally. The source image will not be changed.");
        start_inspection(maximum_bytes);
    }

    void start_inspection(std::size_t maximum_bytes) {
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        set_busy(true);
        try {
            const auto path = source_path_;
            worker_ = std::jthread([this, path, maximum_bytes, token](std::stop_token thread_stop) {
                Completion completion;
                completion.kind = WorkKind::inspect;
                try {
                    auto input = read_bounded_image(path.value(), maximum_bytes, token);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&input)) {
                        completion.error = *failure;
                    } else {
                        auto bytes = std::make_shared<std::string>(std::get<std::string>(std::move(input)));
                        const auto source = std::span<const std::byte>(
                            reinterpret_cast<const std::byte*>(bytes->data()), bytes->size());
                        auto result = metadata::inspect_and_clean_media_metadata(source, {}, 
                            metadata::MediaMetadataPrivacyCleanerOptions{maximum_bytes}, token);
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&result)) {
                            completion.error = *failure;
                        } else {
                            auto report = std::get<metadata::MediaMetadataPrivacyCleanerReport>(std::move(result));
                            std::vector<std::byte>().swap(report.cleaned_bytes);
                            completion.report = std::move(report);
                            completion.source_bytes = std::move(bytes);
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Image metadata inspection stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Image metadata inspection stopped after an internal processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.source_bytes.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                        "Image inspection was cancelled. No partial report is shown.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local inspection worker could not be started.");
        }
    }

    void start_preview() {
        if (busy_ || !source_bytes_ || !inspection_report_) return;
        const auto selection = selected_categories(categories_);
        if (!has_selection(selection)) {
            set_status("Choose at least one category before preparing a removal preview.");
            return;
        }
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        const auto source_bytes = source_bytes_;
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        preview_report_.reset();
        preview_bytes_.reset();
        export_button_->deactivate();
        summary_->copy_label("Preparing a category-based removal preview. The source remains unchanged.");
        set_status("Preparing preview. Metadata values are not shown or logged.");
        set_busy(true);
        try {
            worker_ = std::jthread([this, source_bytes, selection, token](std::stop_token thread_stop) {
                Completion completion;
                completion.kind = WorkKind::preview;
                try {
                    const auto source = std::span<const std::byte>(
                        reinterpret_cast<const std::byte*>(source_bytes->data()), source_bytes->size());
                    auto result = metadata::inspect_and_clean_media_metadata(source, selection, {}, token);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&result)) {
                        completion.error = *failure;
                    } else {
                        completion.report = std::get<metadata::MediaMetadataPrivacyCleanerReport>(std::move(result));
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Removal preview stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Removal preview stopped after an internal processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                        "Removal preview was cancelled. No partial preview is shown.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The preview worker could not be started.");
        }
    }

    void export_new_copy() {
        if (busy_ || !preview_report_ || !preview_bytes_ || !source_path_) return;
        std::string error;
        const auto destination = choose_output_file(*source_path_, preview_report_->format, error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!destination) return;
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        const auto bytes = preview_bytes_;
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        set_status("Writing a new image with exclusive no-overwrite publication.");
        summary_->copy_label("The source remains unchanged. Export uses a new output path and refuses existing files.");
        set_busy(true);
        try {
            worker_ = std::jthread([this, destination = *destination, bytes, token](std::stop_token thread_stop) {
                Completion completion;
                completion.kind = WorkKind::export_copy;
                try {
                    std::string message;
                    std::size_t verified{};
                    const bool written = publish_new_image(destination, *bytes, token, verified, message);
                    completion.verified_output_bytes = verified;
                    completion.status = std::move(message);
                    if (!written) {
                        const auto code = token.stop_requested() || thread_stop.stop_requested()
                            ? nudglet::OperationErrorCode::cancelled : nudglet::OperationErrorCode::io_error;
                        completion.error = make_error(code, completion.status);
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::io_error,
                        "The new cleaned image could not be written.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::io_error,
                        "The new cleaned image could not be written.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The export worker could not be started.");
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_and_inspect:
            choose_and_inspect();
            break;
        case Action::prepare_preview:
            start_preview();
            break;
        case Action::export_copy:
            export_new_copy();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The operation is stopping.");
            }
            break;
        case Action::previous_page:
            if (!busy_ && page_index_ > 0U) { --page_index_; render_page(); }
            break;
        case Action::next_page:
            if (!busy_ && page_index_ + 1U < page_count()) { ++page_index_; render_page(); }
            break;
        }
    }

    [[nodiscard]] const metadata::MediaMetadataPrivacyCleanerReport* visible_report() const noexcept {
        if (preview_report_) return &*preview_report_;
        if (inspection_report_) return &*inspection_report_;
        return nullptr;
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        const auto* report = visible_report();
        if (report == nullptr || report->findings.empty()) return 0U;
        return (report->findings.size() + kPageSize - 1U) / kPageSize;
    }

    void update_page_controls() {
        const auto pages = page_count();
        if (busy_ || pages == 0U) {
            previous_button_->deactivate();
            next_button_->deactivate();
            page_status_->copy_label("No metadata findings to review.");
            return;
        }
        if (page_index_ == 0U) previous_button_->deactivate(); else previous_button_->activate();
        if (page_index_ + 1U >= pages) next_button_->deactivate(); else next_button_->activate();
        const auto* report = visible_report();
        const auto first = page_index_ * kPageSize + 1U;
        const auto last = std::min(report->findings.size(), first + kPageSize - 1U);
        const auto label = "Showing blocks " + std::to_string(first) + "–" + std::to_string(last) +
            " of " + std::to_string(report->findings.size());
        page_status_->copy_label(label.c_str());
    }

    [[nodiscard]] std::string finding_label(std::size_t index) const {
        const auto* report = visible_report();
        if (report == nullptr || index >= report->findings.size()) return {};
        const auto& finding = report->findings[index];
        std::string label = "#" + std::to_string(index + 1U) + "  ";
        label.append(preview_report_ ? (finding.removed ? "[remove] " : "[retain] ") : "[detected] ");
        label.append(finding.block_type);
        label.append("  categories: ").append(mask_name(finding));
        return label;
    }

    void render_page() {
        items_->clear();
        const auto* report = visible_report();
        if (report == nullptr) {
            detail_->copy_label("No metadata values, source path, or file contents are shown here.");
            update_page_controls();
            return;
        }
        const auto first = page_index_ * kPageSize;
        const auto last = std::min(report->findings.size(), first + kPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto label = finding_label(index);
            items_->add(label.c_str());
        }
        items_->value(0);
        if (report->findings.empty()) {
            detail_->copy_label("No recognized metadata blocks were found. This does not prove the pixels or embedded payloads contain no personal data.");
        } else {
            detail_->copy_label("Select a block to review its fixed label, byte range, and possible categories. Metadata values are never displayed.");
        }
        update_page_controls();
    }

    void show_selected_item() {
        const auto* report = visible_report();
        if (report == nullptr || busy_) return;
        const int selected = items_->value();
        if (selected <= 0) return;
        const auto index = page_index_ * kPageSize + static_cast<std::size_t>(selected - 1);
        if (index >= report->findings.size()) return;
        const auto& finding = report->findings[index];
        std::string detail = "Metadata block #" + std::to_string(index + 1U) + "\nBlock: ";
        detail.append(finding.block_type);
        detail.append("\nByte offset: ").append(std::to_string(finding.byte_offset));
        detail.append("\nByte count: ").append(std::to_string(finding.byte_count));
        detail.append("\nPossible categories: ").append(mask_name(finding));
        if (preview_report_) {
            detail.append("\nPreview action: ").append(finding.removed ? "selected for removal" : "retained");
        } else {
            detail.append("\nPreview action: no removal has been applied");
        }
        detail.append("\n\nThe parser does not reveal block values. Removing a block may remove fields outside the selected category.");
        if (detail.size() > kMaximumRenderedBytes) detail.resize(kMaximumRenderedBytes);
        detail_->copy_label(detail.c_str());
    }

    [[nodiscard]] std::string inspection_summary(
        const metadata::MediaMetadataPrivacyCleanerReport& report) const {
        std::array<std::size_t, static_cast<std::size_t>(PrivacyCategory::count)> counts{};
        std::size_t unclassified{};
        for (const auto& finding : report.findings) {
            if (finding.possible_category_mask == 0U) ++unclassified;
            for (std::size_t index = 0U; index < kCategories.size(); ++index) {
                if ((finding.possible_category_mask & kCategories[index].bit) != 0U) ++counts[index];
            }
        }
        std::string text = std::string(metadata::to_string(report.format)) + " image; " +
            std::to_string(report.input_bytes) + " bytes; " +
            std::to_string(report.findings.size()) + " metadata block(s) detected.\n";
        for (std::size_t index = 0U; index < counts.size(); ++index) {
            if (counts[index] == 0U) continue;
            text.append(kCategories[index].label).append(": ").append(std::to_string(counts[index])).append("   ");
        }
        if (unclassified != 0U) text.append("\nUnclassified findings: ").append(std::to_string(unclassified));
        text.append("\nNo removal has been applied. Categories are possible contents, not decoded values.");
        return text;
    }

    [[nodiscard]] std::string preview_summary(
        const metadata::MediaMetadataPrivacyCleanerReport& report) const {
        std::string text = std::to_string(report.removed_block_count) + " block(s) selected for removal; " +
            std::to_string(report.removed_byte_count) + " byte(s) removed.\nOutput size: " +
            std::to_string(report.output_bytes) + " bytes; input size: " +
            std::to_string(report.input_bytes) + " bytes.\n";
        text.append("Selected categories fully applied: ").append(report.selection_fully_applied ? "yes" : "no");
        if (!report.selection_fully_applied) {
            text.append(" — unclassified metadata was retained or a selected category could not be removed completely");
        }
        text.append("\nUnclassified critical metadata retained: ")
            .append(std::to_string(report.unclassified_metadata_retained_count));
        text.append("\nEmbedded image payloads inspected: ")
            .append(report.embedded_image_payloads_inspected ? "yes" : "no");
        text.append("\nPNG compressed text streams validated within bounded expansion: ")
            .append(std::to_string(report.compressed_png_text_streams_validated));
        text.append("\nText values are not displayed or searched. Unknown critical PNG chunks are preserved.");
        return text;
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            choose_button_->deactivate();
            input_limit_->deactivate();
            preview_button_->deactivate();
            export_button_->deactivate();
            for (auto* control : categories_) control->deactivate();
            items_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
            cancel_button_->activate();
        } else {
            choose_button_->activate();
            input_limit_->activate();
            for (auto* control : categories_) control->activate();
            items_->activate();
            cancel_button_->deactivate();
            if (source_bytes_ && inspection_report_) preview_button_->activate();
            else preview_button_->deactivate();
            if (preview_report_ && preview_bytes_) export_button_->activate();
            else export_button_->deactivate();
            update_page_controls();
        }
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(result_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completed->error) {
            const auto message = std::string(completed->error->message);
            if (completed->kind == WorkKind::inspect) {
                source_bytes_.reset();
                inspection_report_.reset();
                preview_report_.reset();
                preview_bytes_.reset();
                items_->clear();
                summary_->copy_label("No complete metadata report is available.");
            } else if (completed->kind == WorkKind::preview) {
                preview_report_.reset();
                preview_bytes_.reset();
                if (inspection_report_) summary_->copy_label(inspection_summary(*inspection_report_).c_str());
            } else if (!completed->status.empty()) {
                // The exclusive writer may report a post-publication verification limitation.
                set_status(completed->status);
            }
            if (completed->kind != WorkKind::export_copy || completed->status.empty()) set_status(message);
            if (completed->kind != WorkKind::export_copy) render_page();
            return;
        }
        if (completed->kind == WorkKind::inspect) {
            if (!completed->report || !completed->source_bytes) {
                set_status("Inspection produced no complete report.");
                return;
            }
            inspection_report_ = std::move(completed->report);
            source_bytes_ = std::move(completed->source_bytes);
            preview_report_.reset();
            preview_bytes_.reset();
            page_index_ = 0U;
            summary_->copy_label(inspection_summary(*inspection_report_).c_str());
            preview_button_->activate();
            export_button_->deactivate();
            set_status("Inspection complete. The source image was not changed.");
            render_page();
            return;
        }
        if (completed->kind == WorkKind::preview) {
            if (!completed->report) {
                set_status("No complete removal preview was produced.");
                return;
            }
            preview_bytes_ = std::make_shared<const std::vector<std::byte>>(
                std::move(completed->report->cleaned_bytes));
            std::vector<std::byte>().swap(completed->report->cleaned_bytes);
            preview_report_ = std::move(completed->report);
            page_index_ = 0U;
            summary_->copy_label(preview_summary(*preview_report_).c_str());
            export_button_->activate();
            set_status("Removal preview ready. Nothing has been written; export creates a new file only.");
            render_page();
            return;
        }
        std::string export_message = completed->status.empty()
            ? "A new image was created with exclusive no-overwrite output."
            : completed->status;
        export_message.append(" Verified output size: ").append(
            std::to_string(completed->verified_output_bytes)).append(" bytes. The source image is unchanged.");
        set_status(export_message);
        summary_->copy_label(preview_report_ ? preview_summary(*preview_report_).c_str()
                                             : "The source image was unchanged.");
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* preview_button_{};
    Fl_Button* export_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Input* input_limit_{};
    std::array<Fl_Check_Button*, static_cast<std::size_t>(PrivacyCategory::count)> categories_{};
    Fl_Hold_Browser* items_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Box* page_status_{};
    Fl_Box* detail_{};
    std::array<ActionContext, 6U> contexts_{};
    std::optional<std::filesystem::path> source_path_;
    std::shared_ptr<const std::string> source_bytes_;
    std::optional<metadata::MediaMetadataPrivacyCleanerReport> inspection_report_;
    std::optional<metadata::MediaMetadataPrivacyCleanerReport> preview_report_;
    std::shared_ptr<const std::vector<std::byte>> preview_bytes_;
    std::size_t page_index_{};
    bool busy_{};
    std::stop_source cancellation_;
    std::jthread worker_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
};

MediaMetadataPrivacyCleanerWorkspace::MediaMetadataPrivacyCleanerWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

MediaMetadataPrivacyCleanerWorkspace::~MediaMetadataPrivacyCleanerWorkspace() = default;

} // namespace nudglet::desktop
