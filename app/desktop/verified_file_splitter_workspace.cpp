// SPDX-License-Identifier: GPL-3.0-only
#include "verified_file_splitter_workspace.h"

#include "nudglet/diagnostics/verified_file_splitter.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>

namespace nudglet::desktop {
namespace {

using nudglet::diagnostics::VerifiedFileJoinOptions;
using nudglet::diagnostics::VerifiedFileSplitOptions;
using nudglet::diagnostics::join_file_verified;
using nudglet::diagnostics::parse_verified_file_manifest;
using nudglet::diagnostics::split_file_verified;

constexpr double kPollIntervalSeconds = 0.1;
constexpr std::uint64_t kBytesPerMegabyte = 1U << 20U;
constexpr std::uint64_t kBytesPerGigabyte = 1ULL << 30U;
constexpr std::size_t kManifestPreviewBytes = 16U << 20U;
constexpr std::size_t kReportDisplayBytes = 1U << 20U;

enum class Action { choose_split_input, choose_split_directory, start_split, cancel,
                    choose_manifest, choose_join_output, inspect_manifest, start_join };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    bool succeeded{};
    std::string report;
};

[[nodiscard]] std::string path_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] std::string visible_status(std::string_view input) {
    std::string result;
    result.reserve(std::min(input.size(), std::size_t{300U}));
    for (const unsigned char ch : input) {
        if (result.size() >= 300U) break;
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch < 0x20U || ch == 0x7FU) result.push_back(' ');
        else if (ch == '@') result.append("＠");
        else result.push_back(static_cast<char>(ch));
    }
    return result;
}

[[nodiscard]] bool parse_positive_integer(const Fl_Input& input, std::uint64_t minimum,
                                          std::uint64_t maximum, std::uint64_t& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::uint64_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed < minimum || parsed > maximum)
        return false;
    value = parsed;
    return true;
}

[[nodiscard]] std::filesystem::path input_path(const Fl_Input& input) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return {};
    return std::filesystem::u8path(raw);
}

[[nodiscard]] Completion inspect_manifest(const std::filesystem::path& manifest_path,
                                           std::stop_token cancellation) {
    if (manifest_path.empty()) return {false, "Choose a split manifest before inspecting it."};
    std::ifstream stream(manifest_path, std::ios::binary);
    if (!stream) return {false, "The manifest could not be opened for local reading."};
    std::string contents;
    contents.reserve(64U << 10U);
    std::array<char, 8192> block{};
    while (stream) {
        if (cancellation.stop_requested()) return {false, "Manifest inspection was cancelled."};
        stream.read(block.data(), static_cast<std::streamsize>(block.size()));
        const auto read = stream.gcount();
        if (read <= 0) break;
        const auto count = static_cast<std::size_t>(read);
        if (count > kManifestPreviewBytes - contents.size())
            return {false, "The manifest exceeds the 16 MiB inspection limit."};
        contents.append(block.data(), count);
    }
    if (!stream.eof()) return {false, "The manifest could not be read completely."};
    const auto parsed = parse_verified_file_manifest(
        contents, nudglet::diagnostics::kVerifiedFileSplitterMaximumChunks, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&parsed)) return {false, error->message};
    const auto& manifest = std::get<nudglet::diagnostics::VerifiedFileManifest>(parsed);
    std::string report;
    report.reserve(1024U);
    report.append("Manifest structure is valid. This inspection does not read or verify chunk files.\n\n");
    report.append("Original name: "); report.append(visible_status(manifest.original_name));
    report.append("\nOriginal size: "); report.append(std::to_string(manifest.original_size));
    report.append(" bytes\nChunk size: "); report.append(std::to_string(manifest.chunk_size));
    report.append(" bytes\nChunk count: "); report.append(std::to_string(manifest.chunks.size()));
    report.append("\nOriginal SHA-256: "); report.append(manifest.original_sha256);
    report.append("\n\nSelect Join to verify every chunk and reconstructed hash before a new output is created.");
    return {true, std::move(report)};
}

} // namespace

class VerifiedFileSplitterWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_ui(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr && parent_tabs_ != nullptr) {
            parent_tabs_->remove(page_);
            delete page_;
        }
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->perform(context->action);
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        std::optional<Completion> completed;
        {
            std::lock_guard lock(self->completion_mutex_);
            if (self->completion_.has_value()) {
                completed = std::move(self->completion_);
                self->completion_.reset();
            }
        }
        if (completed.has_value()) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->set_controls_active(true);
            self->report_->value(completed->report.c_str());
            self->set_status(completed->succeeded ? "Operation finished." : completed->report);
        }
        if (self->busy_) Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

private:
    void build_ui() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Verified File Splitter & Joiner");
        page_->begin();

        auto* title = new Fl_Box(x + 12, y + 10, width - 24, 28, "Verified File Splitter & Joiner");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        status_ = new Fl_Box(x + 12, y + 40, width - 24, 24,
                             "Split writes new chunks then a manifest; Join verifies every chunk before creating a new output.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);

        auto* split_heading = new Fl_Box(x + 12, y + 70, width - 24, 22, "Split a file");
        split_heading->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        split_heading->labelfont(FL_BOLD);
        split_input_ = new Fl_Input(x + 12, y + 96, width - 158, 26, "Source file");
        split_input_->align(FL_ALIGN_LEFT);
        auto* split_input_button = new Fl_Button(x + width - 134, y + 96, 122, 26, "Choose File…");
        contexts_[0] = {this, Action::choose_split_input};
        split_input_button->callback(action_callback, &contexts_[0]);
        split_directory_ = new Fl_Input(x + 12, y + 128, width - 158, 26, "Output directory");
        split_directory_->align(FL_ALIGN_LEFT);
        auto* split_directory_button = new Fl_Button(x + width - 134, y + 128, 122, 26, "Choose Folder…");
        contexts_[1] = {this, Action::choose_split_directory};
        split_directory_button->callback(action_callback, &contexts_[1]);
        auto* chunk_size_label = new Fl_Box(x + 12, y + 160, 110, 24, "Chunk size (MiB)");
        chunk_size_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        chunk_size_ = new Fl_Int_Input(x + 122, y + 160, 88, 24);
        chunk_size_->value("8");
        auto* split_limit_label = new Fl_Box(x + 228, y + 160, 160, 24, "Maximum input (GiB)");
        split_limit_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        split_limit_ = new Fl_Int_Input(x + 388, y + 160, 88, 24);
        split_limit_->value("16");
        split_button_ = new Fl_Button(x + 12, y + 190, 150, 30, "Split into Chunks");
        contexts_[2] = {this, Action::start_split};
        split_button_->callback(action_callback, &contexts_[2]);
        split_cancel_button_ = new Fl_Button(x + 172, y + 190, 100, 30, "Cancel");
        contexts_[3] = {this, Action::cancel};
        split_cancel_button_->callback(action_callback, &contexts_[3]);
        split_cancel_button_->deactivate();

        auto* join_heading = new Fl_Box(x + 12, y + 232, width - 24, 22, "Join and verify chunks");
        join_heading->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        join_heading->labelfont(FL_BOLD);
        manifest_input_ = new Fl_Input(x + 12, y + 258, width - 158, 26, "Manifest file");
        manifest_input_->align(FL_ALIGN_LEFT);
        auto* manifest_button = new Fl_Button(x + width - 134, y + 258, 122, 26, "Choose Manifest…");
        contexts_[4] = {this, Action::choose_manifest};
        manifest_button->callback(action_callback, &contexts_[4]);
        join_output_ = new Fl_Input(x + 12, y + 290, width - 158, 26, "New output file");
        join_output_->align(FL_ALIGN_LEFT);
        auto* output_button = new Fl_Button(x + width - 134, y + 290, 122, 26, "Choose Output…");
        contexts_[5] = {this, Action::choose_join_output};
        output_button->callback(action_callback, &contexts_[5]);
        auto* join_limit_label = new Fl_Box(x + 12, y + 322, 160, 24, "Maximum output (GiB)");
        join_limit_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        join_limit_ = new Fl_Int_Input(x + 172, y + 322, 88, 24);
        join_limit_->value("16");
        inspect_button_ = new Fl_Button(x + 280, y + 322, 142, 28, "Inspect Manifest");
        contexts_[6] = {this, Action::inspect_manifest};
        inspect_button_->callback(action_callback, &contexts_[6]);
        join_button_ = new Fl_Button(x + 432, y + 322, 140, 28, "Join and Verify");
        contexts_[7] = {this, Action::start_join};
        join_button_->callback(action_callback, &contexts_[7]);
        join_cancel_button_ = new Fl_Button(x + 582, y + 322, 100, 28, "Cancel");
        contexts_[8] = {this, Action::cancel};
        join_cancel_button_->callback(action_callback, &contexts_[8]);
        join_cancel_button_->deactivate();

        auto* report_label = new Fl_Box(x + 12, y + 358, width - 24, 22, "Review report");
        report_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        report_ = new Fl_Multiline_Output(x + 12, y + 382, width - 24, std::max(100, height - 454));
        report_->align(FL_ALIGN_TOP_LEFT);
        report_->value("Select a file or manifest to begin. Splitting requires an existing output directory. Joining requires a new output path.");

        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view message) {
        const auto label = "Status: " + visible_status(message);
        status_->copy_label(label.c_str());
    }

    void set_controls_active(bool active) {
        auto set = [active](Fl_Widget* widget) {
            if (widget == nullptr) return;
            if (active) widget->activate();
            else widget->deactivate();
        };
        set(split_input_);
        set(split_directory_);
        set(chunk_size_);
        set(split_limit_);
        set(split_button_);
        set(manifest_input_);
        set(join_output_);
        set(join_limit_);
        set(inspect_button_);
        set(join_button_);
        split_cancel_button_->deactivate();
        join_cancel_button_->deactivate();
        if (!active) {
            split_cancel_button_->activate();
            join_cancel_button_->activate();
        }
    }

    void choose_file(Fl_Input& target, int type, std::string_view title, std::string_view filter = {}) {
        Fl_Native_File_Chooser chooser;
        chooser.type(type);
        const std::string title_copy(title);
        chooser.title(title_copy.c_str());
        if (!filter.empty()) {
            const std::string filter_copy(filter);
            chooser.filter(filter_copy.c_str());
        }
        const int result = chooser.show();
        if (result == 0 && chooser.filename() != nullptr) target.value(chooser.filename());
        else if (result < 0) set_status("The native file picker could not be opened.");
    }

    void launch_split() {
        std::filesystem::path input;
        std::filesystem::path directory;
        try {
            input = input_path(*split_input_);
            directory = input_path(*split_directory_);
        } catch (const std::exception&) {
            set_status("A split path is not valid UTF-8.");
            return;
        }
        std::uint64_t chunk_mib{};
        std::uint64_t maximum_gib{};
        if (input.empty() || directory.empty() ||
            !parse_positive_integer(*chunk_size_, 1U, 1024U, chunk_mib) ||
            !parse_positive_integer(*split_limit_, 1U, 1024U, maximum_gib)) {
            set_status("Choose both paths and use chunk sizes from 1–1024 MiB and maximum input from 1–1024 GiB.");
            return;
        }
        VerifiedFileSplitOptions options;
        options.output_directory = std::move(directory);
        options.chunk_size = chunk_mib * kBytesPerMegabyte;
        options.maximum_input_bytes = maximum_gib * kBytesPerGigabyte;
        launch([input = std::move(input), options = std::move(options)](std::stop_token token) mutable {
            const auto result = split_file_verified(input, options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result))
                return Completion{false, error->message};
            const auto& split = std::get<nudglet::diagnostics::VerifiedFileSplitResult>(result);
            std::string summary = "Split completed. The manifest was written last.\n\nOriginal file: ";
            summary.append(visible_status(split.manifest.original_name));
            summary.append("\nOriginal size: ");
            summary.append(std::to_string(split.manifest.original_size));
            summary.append(" bytes\nChunks: ");
            summary.append(std::to_string(split.manifest.chunks.size()));
            summary.append("\nChunk size: ");
            summary.append(std::to_string(split.manifest.chunk_size));
            summary.append(" bytes\nOriginal SHA-256: ");
            summary.append(split.manifest.original_sha256);
            summary.append("\nManifest: ");
            summary.append(visible_status(path_utf8(split.manifest_path)));
            return Completion{true, std::move(summary)};
        }, "Splitting locally with bounded streaming and checksums…");
    }

    void launch_join() {
        std::filesystem::path manifest;
        std::filesystem::path output;
        try {
            manifest = input_path(*manifest_input_);
            output = input_path(*join_output_);
        } catch (const std::exception&) {
            set_status("A join path is not valid UTF-8.");
            return;
        }
        std::uint64_t maximum_gib{};
        if (manifest.empty() || output.empty() ||
            !parse_positive_integer(*join_limit_, 1U, 1024U, maximum_gib)) {
            set_status("Choose a manifest, a new output path, and a maximum output limit from 1–1024 GiB.");
            return;
        }
        VerifiedFileJoinOptions options;
        options.maximum_output_bytes = maximum_gib * kBytesPerGigabyte;
        launch([manifest = std::move(manifest), output = std::move(output), options](std::stop_token token) {
            const auto result = join_file_verified(manifest, output, options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result))
                return Completion{false, error->message};
            std::string summary = "Join completed. Every chunk and the complete SHA-256 were verified before the output was created.\n\nOutput: ";
            summary.append(visible_status(path_utf8(std::get<std::filesystem::path>(result))));
            return Completion{true, std::move(summary)};
        }, "Verifying chunks and complete-file SHA-256 before writing the new output…");
    }

    void launch_inspection() {
        std::filesystem::path manifest;
        try {
            manifest = input_path(*manifest_input_);
        } catch (const std::exception&) {
            set_status("The manifest path is not valid UTF-8.");
            return;
        }
        if (manifest.empty()) {
            set_status("Choose a manifest before inspection.");
            return;
        }
        launch([manifest = std::move(manifest)](std::stop_token token) {
            return inspect_manifest(manifest, token);
        }, "Reading the bounded manifest locally…");
    }

    template <typename Work>
    void launch(Work work, std::string_view status) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        busy_ = true;
        set_controls_active(false);
        report_->value("");
        set_status(status);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token token) mutable {
            Completion completed;
            try {
                completed = work(token);
            } catch (const std::exception& error) {
                completed = {false, std::string("Operation failed: ") + error.what()};
            } catch (...) {
                completed = {false, "Operation failed with an unknown error."};
            }
            if (completed.report.size() > kReportDisplayBytes) {
                constexpr std::string_view notice = "\n[Report display truncated at 1 MiB.]";
                completed.report.resize(kReportDisplayBytes - notice.size());
                completed.report.append(notice);
            }
            {
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(completed);
            }
        });
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_split_input:
            choose_file(*split_input_, Fl_Native_File_Chooser::BROWSE_FILE, "Choose a file to split");
            break;
        case Action::choose_split_directory:
            choose_file(*split_directory_, Fl_Native_File_Chooser::BROWSE_DIRECTORY,
                        "Choose an existing output directory");
            break;
        case Action::start_split:
            launch_split();
            break;
        case Action::choose_manifest:
            choose_file(*manifest_input_, Fl_Native_File_Chooser::BROWSE_FILE, "Choose a split manifest",
                        "JSON manifests\t*.json\nAll files\t*");
            break;
        case Action::choose_join_output:
            choose_file(*join_output_, Fl_Native_File_Chooser::BROWSE_SAVE_FILE,
                        "Choose a new reconstruction output path");
            break;
        case Action::inspect_manifest:
            launch_inspection();
            break;
        case Action::start_join:
            launch_join();
            break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested; partial split outputs are governed by the operation result.");
            }
            break;
        }
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Box* status_{};
    Fl_Input* split_input_{};
    Fl_Input* split_directory_{};
    Fl_Int_Input* chunk_size_{};
    Fl_Int_Input* split_limit_{};
    Fl_Button* split_button_{};
    Fl_Button* split_cancel_button_{};
    Fl_Input* manifest_input_{};
    Fl_Input* join_output_{};
    Fl_Int_Input* join_limit_{};
    Fl_Button* inspect_button_{};
    Fl_Button* join_button_{};
    Fl_Button* join_cancel_button_{};
    Fl_Multiline_Output* report_{};
    std::array<ActionContext, 9> contexts_{};
    std::jthread worker_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
};

VerifiedFileSplitterWorkspace::VerifiedFileSplitterWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

VerifiedFileSplitterWorkspace::~VerifiedFileSplitterWorkspace() = default;

} // namespace nudglet::desktop
