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

#include "release_artifact_preflight_workspace.h"

#include "nudglet/diagnostics/release_artifact_preflight.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace artifact = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumRootPathBytes = 16U << 10U;
constexpr std::size_t kMaximumProfileFieldBytes = 256U << 10U;
constexpr std::size_t kFindingsPerPage = 40U;
constexpr std::size_t kMaximumFindingRowBytes = 700U;
constexpr std::size_t kMaximumDetailBytes = 32U << 10U;
constexpr std::size_t kDesktopMaximumEntries = 50'000U;
constexpr std::size_t kDesktopMaximumDepth = 128U;
constexpr std::size_t kDesktopMaximumFindings = 5'000U;
constexpr std::size_t kDesktopMaximumDuplicateHashBytes = 128U << 20U;
constexpr std::size_t kDesktopMaximumDuplicateFileBytes = 8U << 20U;
constexpr std::size_t kDesktopMaximumDuplicateComparisons = 5'000U;
constexpr std::size_t kDesktopMaximumDuplicateComparisonBytes = 256U << 20U;
constexpr std::size_t kDesktopMaximumArchitectureBytes = 32U << 20U;

enum class Action { choose_package, analyze, cancel, previous_page, next_page };
struct ActionContext { void* owner{}; Action action{}; };

struct Completion {
    std::optional<artifact::ReleaseArtifactPreflightReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    // Mounted remote filesystems cannot be identified portably on POSIX.
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool valid_utf8_sequence(std::string_view text, std::size_t offset,
                                       std::size_t& length, std::uint32_t& codepoint) noexcept {
    const auto first = static_cast<unsigned char>(text[offset]);
    if (first < 0x80U) { length = 1U; codepoint = first; return true; }
    if (first >= 0xc2U && first <= 0xdfU) { length = 2U; codepoint = first & 0x1fU; }
    else if (first >= 0xe0U && first <= 0xefU) { length = 3U; codepoint = first & 0x0fU; }
    else if (first >= 0xf0U && first <= 0xf4U) { length = 4U; codepoint = first & 0x07U; }
    else { length = 0U; codepoint = 0U; return false; }
    if (length > text.size() - offset) return false;
    for (std::size_t index = 1U; index < length; ++index) {
        const auto byte = static_cast<unsigned char>(text[offset + index]);
        if ((byte & 0xc0U) != 0x80U) return false;
        codepoint = (codepoint << 6U) | (byte & 0x3fU);
    }
    if ((length == 3U && codepoint < 0x800U) || (length == 4U && codepoint < 0x10000U) ||
        (codepoint >= 0xd800U && codepoint <= 0xdfffU) || codepoint > 0x10ffffU) return false;
    return true;
}

[[nodiscard]] std::string safe_display(std::string_view text, std::size_t maximum = kMaximumDetailBytes) {
    static constexpr char hex[] = "0123456789ABCDEF";
    struct HiddenSequence { std::string_view bytes; std::string_view escaped; };
    static constexpr std::array<HiddenSequence, 32U> hidden_sequences{{
        {"\xC2\xAD", "\\u00AD"}, {"\xCD\x8F", "\\u034F"},
        {"\xE1\x85\x9F", "\\u115F"}, {"\xE1\x85\xA0", "\\u1160"},
        {"\xE1\x9E\xB4", "\\u17B4"}, {"\xE1\x9E\xB5", "\\u17B5"},
        {"\xE1\xA0\x8B", "\\u180B"}, {"\xE1\xA0\x8C", "\\u180C"},
        {"\xE1\xA0\x8D", "\\u180D"}, {"\xE1\xA0\x8E", "\\u180E"},
        {"\xE1\xA0\x8F", "\\u180F"}, {"\xE2\x80\x8B", "\\u200B"},
        {"\xE2\x80\x8C", "\\u200C"}, {"\xE2\x80\x8D", "\\u200D"},
        {"\xE2\x80\x8E", "\\u200E"}, {"\xE2\x80\x8F", "\\u200F"},
        {"\xE2\x80\xA8", "\\u2028"}, {"\xE2\x80\xA9", "\\u2029"},
        {"\xE2\x80\xAA", "\\u202A"}, {"\xE2\x80\xAB", "\\u202B"},
        {"\xE2\x80\xAC", "\\u202C"}, {"\xE2\x80\xAD", "\\u202D"},
        {"\xE2\x80\xAE", "\\u202E"}, {"\xE2\x81\xA6", "\\u2066"},
        {"\xE2\x81\xA7", "\\u2067"}, {"\xE2\x81\xA8", "\\u2068"},
        {"\xE2\x81\xA9", "\\u2069"}, {"\xE2\x81\xA0", "\\u2060"},
        {"\xE2\x81\xA1", "\\u2061"}, {"\xE2\x81\xA2", "\\u2062"},
        {"\xEF\xBB\xBF", "\\uFEFF"}, {"\xE2\x81\xA3", "\\u2063"},
    }};
    std::string result;
    result.reserve(std::min(text.size() + 16U, maximum));
    for (std::size_t offset = 0U; offset < text.size() && result.size() < maximum;) {
        bool hidden = false;
        for (const auto& sequence : hidden_sequences) {
            if (sequence.bytes.size() <= text.size() - offset &&
                text.substr(offset, sequence.bytes.size()) == sequence.bytes) {
                result.append(sequence.escaped);
                offset += sequence.bytes.size();
                hidden = true;
                break;
            }
        }
        if (hidden) continue;
        std::size_t length{};
        std::uint32_t codepoint{};
        if (!valid_utf8_sequence(text, offset, length, codepoint)) {
            const auto byte = static_cast<unsigned char>(text[offset++]);
            result.append("\\x").push_back(hex[byte >> 4U]);
            result.push_back(hex[byte & 0x0fU]);
            continue;
        }
        if (codepoint < 0x20U || (codepoint >= 0x7fU && codepoint <= 0x9fU) || codepoint == '@') {
            for (std::size_t index = 0U; index < length; ++index) {
                const auto byte = static_cast<unsigned char>(text[offset + index]);
                result.append("\\x").push_back(hex[byte >> 4U]);
                result.push_back(hex[byte & 0x0fU]);
            }
        } else {
            result.append(text.substr(offset, length));
        }
        offset += length;
    }
    if (result.size() >= maximum && text.size() > result.size()) result.append("...");
    return result;
}

[[nodiscard]] std::string truncate_utf8(std::string value, std::size_t maximum) {
    if (value.size() <= maximum) return value;
    std::size_t end = maximum > 3U ? maximum - 3U : 0U;
    while (end > 0U && end < value.size() &&
           (static_cast<unsigned char>(value[end]) & 0xc0U) == 0x80U) --end;
    value.resize(end);
    value.append("...");
    return value;
}

[[nodiscard]] std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r')) text.remove_prefix(1U);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) text.remove_suffix(1U);
    return text;
}

[[nodiscard]] std::optional<std::vector<std::string>> parse_lines(const Fl_Multiline_Input& input,
                                                                  std::size_t maximum_items,
                                                                  std::string_view field_name,
                                                                  std::string& error) {
    const char* raw = input.value();
    const std::string_view text = raw == nullptr ? std::string_view{} : std::string_view(raw);
    if (text.size() > kMaximumProfileFieldBytes) {
        error = std::string(field_name) + " exceeds the 256 KiB input limit.";
        return std::nullopt;
    }
    std::vector<std::string> values;
    std::size_t start{};
    while (start <= text.size()) {
        const auto end = text.find('\n', start);
        const auto line_end = end == std::string_view::npos ? text.size() : end;
        const auto line = trim(text.substr(start, line_end - start));
        if (!line.empty()) {
            if (values.size() >= maximum_items) {
                error = std::string(field_name) + " has too many entries.";
                return std::nullopt;
            }
            values.emplace_back(line);
        }
        if (end == std::string_view::npos) break;
        start = end + 1U;
    }
    return values;
}

[[nodiscard]] bool parse_size_mib(const Fl_Int_Input& input, std::uintmax_t& output) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::uint64_t value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value == 0U || value > 2048U) return false;
    output = static_cast<std::uintmax_t>(value) << 20U;
    return true;
}

[[nodiscard]] std::optional<artifact::ReleaseArtifactVersionMetadata>
parse_metadata_entry(std::string_view value) {
    const auto separator = value.find(':');
    if (separator == std::string_view::npos || separator == 0U || separator + 1U >= value.size()) return std::nullopt;
    const auto format_name = value.substr(0U, separator);
    artifact::ReleaseArtifactVersionFormat format{};
    if (format_name == "plain_text") format = artifact::ReleaseArtifactVersionFormat::plain_text;
    else if (format_name == "json") format = artifact::ReleaseArtifactVersionFormat::json;
    else if (format_name == "plist_xml") format = artifact::ReleaseArtifactVersionFormat::plist_xml;
    else return std::nullopt;
    return artifact::ReleaseArtifactVersionMetadata{std::string(value.substr(separator + 1U)), format};
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 20, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 30, label);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

} // namespace

namespace release_artifact_preflight_workspace_detail {

ReviewResult review_local_package(const std::filesystem::path& package_root,
                                  const artifact::ReleaseArtifactPreflightOptions& options,
                                  std::stop_token cancellation,
                                  std::stop_token worker_cancellation,
                                  const PreflightRunner& runner) {
    const auto cancelled = [&] { return cancellation.stop_requested() || worker_cancellation.stop_requested(); };
    if (cancelled()) {
        return ReviewResult{std::nullopt, make_error(nudglet::OperationErrorCode::cancelled,
            "Package review was canceled. No partial report is available.")};
    }
    if (package_root.empty()) {
        return ReviewResult{std::nullopt, make_error(nudglet::OperationErrorCode::invalid_input,
            "Choose one local package folder.")};
    }
    try {
        const auto encoded_root = package_root.generic_u8string();
        if (encoded_root.size() > kMaximumRootPathBytes || is_remote_path(package_root)) {
            return ReviewResult{std::nullopt, make_error(nudglet::OperationErrorCode::invalid_input,
                "Choose a local package folder within the desktop path limit.")};
        }
        auto result = runner
            ? runner(package_root, options, cancellation)
            : artifact::preflight_release_artifact(package_root, options, cancellation);
        if (cancelled()) {
            return ReviewResult{std::nullopt, make_error(nudglet::OperationErrorCode::cancelled,
                "Package review was canceled. No partial report is available.")};
        }
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            return ReviewResult{std::nullopt, *error};
        }
        return ReviewResult{std::get<artifact::ReleaseArtifactPreflightReport>(std::move(result)), std::nullopt};
    } catch (const std::exception&) {
        return ReviewResult{std::nullopt, make_error(nudglet::OperationErrorCode::internal_error,
            "Package review stopped after an internal processing error.")};
    } catch (...) {
        return ReviewResult{std::nullopt, make_error(nudglet::OperationErrorCode::internal_error,
            "Package review stopped after an internal processing error.")};
    }
}

std::string package_selection_label(bool selected) {
    return selected
        ? "Package folder selected. Its full path is hidden in this workspace."
        : "No package folder selected; its full path stays hidden.";
}

std::string package_relative_path_for_display(std::string_view path) {
    return path.empty() ? "(package-level)" : safe_display(path, 4096U);
}

std::string public_review_error_message(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The package folder or review profile could not be used.";
    case nudglet::OperationErrorCode::not_found:
        return "The selected package folder or one of its entries is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "Access to a package entry was denied.";
    case nudglet::OperationErrorCode::io_error:
        return "A package entry could not be read completely.";
    case nudglet::OperationErrorCode::cancelled:
        return "Package review was canceled. No partial report is available.";
    case nudglet::OperationErrorCode::unsupported:
        return "This package review operation is not supported on this system.";
    case nudglet::OperationErrorCode::internal_error:
        return "Package review stopped after an internal processing error.";
    }
    return "Package review stopped unexpectedly.";
}

} // namespace release_artifact_preflight_workspace_detail

class ReleaseArtifactPreflightWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) { worker_.request_stop(); worker_.join(); }
        parent_->remove(page_);
        delete page_;
    }

private:
    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    static void input_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) {
            self->clear_report();
            self->set_status("Profile changed. Run the preflight again to refresh results.");
        }
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_completion();
        if (self->busy_) Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_ui() {
        const int x = parent_->x(), y = parent_->y(), width = parent_->w(), height = parent_->h();
        const int left = x + 14, full = std::max(140, width - 28);
        const bool wide_controls = full >= 930;
        const int content_y = y + (wide_controls ? 111 : 151);
        const int content_height = std::max(180, height - (wide_controls ? 182 : 222));

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Release Artifact Preflight");
        page_->begin();
        auto* intro = new Fl_Box(left, y + 8, full, 48,
            "Review an explicitly selected expanded package folder against a target profile. The scan is read-only and does not launch files. Windows network paths are rejected; POSIX mounted network folders cannot be identified portably. Paths shown in results are package-relative and escaped.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        package_label_ = new Fl_Box(left, y + 60, std::max(120, full - 150), 28, "");
        const auto package_label = release_artifact_preflight_workspace_detail::package_selection_label(false);
        package_label_->copy_label(package_label.c_str());
        package_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        choose_button_ = make_button(left + full - 140, y + 59, 140, "Choose package folder…");

        const int profile_row_y = y + 91;
        make_caption(left, profile_row_y, 80, "Target OS");
        platform_choice_ = new Fl_Choice(left + 82, profile_row_y, wide_controls ? 130 : 124, 28);
        platform_choice_->add("Choose target OS");
        platform_choice_->add("Linux"); platform_choice_->add("Windows"); platform_choice_->add("macOS");
        platform_choice_->value(0);
        make_caption(left + (wide_controls ? 222 : 218), profile_row_y, 90, "Architecture");
        architecture_choice_ = new Fl_Choice(left + (wide_controls ? 312 : 304), profile_row_y,
                                              wide_controls ? 120 : 126, 28);
        architecture_choice_->add("Choose architecture");
        architecture_choice_->add("x86"); architecture_choice_->add("x86_64");
        architecture_choice_->add("arm64"); architecture_choice_->add("universal (macOS)");
        architecture_choice_->value(0);
        const int secondary_row_y = wide_controls ? profile_row_y : y + 121;
        const int version_label_x = wide_controls ? left + 443 : left;
        const int version_input_x = wide_controls ? left + 553 : left + 111;
        const int size_label_x = wide_controls ? left + 689 : left + 220;
        const int size_input_x = wide_controls ? left + 821 : left + 345;
        make_caption(version_label_x, secondary_row_y, wide_controls ? 110 : 105, "Expected version");
        version_input_ = new Fl_Input(version_input_x, secondary_row_y, wide_controls ? 126 : 100, 28);
        version_input_->maximum_size(128);
        make_caption(size_label_x, secondary_row_y, wide_controls ? 132 : 122, "Flag above MiB");
        maximum_size_input_ = new Fl_Int_Input(size_input_x, secondary_row_y, wide_controls ? 80 : 72, 28);
        maximum_size_input_->maximum_size(4);

        content_tabs_ = new Fl_Tabs(left, content_y, full, content_height);
        content_tabs_->begin();
        profile_page_ = new Fl_Group(left, content_y + 24, full, content_height - 24, "Expected contents");
        profile_page_->begin();
        auto* help = new Fl_Box(left + 10, content_y + 31, full - 20, 34,
            "One entry per line. Resource and license paths must be relative to this folder. Version rows use plain_text:path, json:path, or plist_xml:path.");
        help->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        help->labelsize(11);

        const int col_gap = 12;
        const int col_width = std::max(120, (full - 32 - col_gap) / 2);
        const int left_col = left + 10, right_col = left_col + col_width + col_gap;
        const int first_y = content_y + 72;
        make_caption(left_col, first_y, col_width, "Required runtime library basenames (optional)");
        runtime_libraries_ = new Fl_Multiline_Input(left_col, first_y + 21, col_width,
                                                     std::max(75, (content_height - 135) / 2));
        runtime_libraries_->maximum_size(static_cast<int>(kMaximumProfileFieldBytes));
        runtime_libraries_->textsize(11);
        make_caption(right_col, first_y, col_width, "Required resource relative paths (optional)");
        resources_ = new Fl_Multiline_Input(right_col, first_y + 21, col_width,
                                             std::max(75, (content_height - 135) / 2));
        resources_->maximum_size(static_cast<int>(kMaximumProfileFieldBytes));
        resources_->textsize(11);

        const int second_y = first_y + std::max(75, (content_height - 135) / 2) + 28;
        make_caption(left_col, second_y, col_width, "Required license relative paths (optional)");
        license_paths_ = new Fl_Multiline_Input(left_col, second_y + 21, col_width,
                                                 std::max(70, (content_height - 135) / 2));
        license_paths_->maximum_size(static_cast<int>(kMaximumProfileFieldBytes));
        license_paths_->textsize(11);
        make_caption(right_col, second_y, col_width, "Version metadata files (at least one required)");
        metadata_paths_ = new Fl_Multiline_Input(right_col, second_y + 21, col_width,
                                                  std::max(70, (content_height - 135) / 2));
        metadata_paths_->maximum_size(static_cast<int>(kMaximumProfileFieldBytes));
        metadata_paths_->textsize(11);
        profile_page_->end();

        results_page_ = new Fl_Group(left, content_y + 24, full, content_height - 24, "Findings");
        results_page_->begin();
        result_summary_ = new Fl_Multiline_Output(left + 10, content_y + 31, full - 20, 66,
                                                  "Scan summary and coverage");
        result_summary_->align(FL_ALIGN_TOP_LEFT);
        result_summary_->value("No complete package review is available.");
        make_caption(left + 10, content_y + 100, full - 20,
                     "Findings — a clean list covers only the configured checks and recognized binary formats");
        const int findings_y = content_y + 122;
        const int detail_height = 84;
        findings_ = new Fl_Browser(left + 10, findings_y, full - 20,
                                   std::max(85, content_height - 218 - detail_height));
        findings_->type(FL_HOLD_BROWSER);
        findings_->textsize(11);
        findings_->callback(finding_selection_callback, this);
        make_caption(left + 10, findings_y + findings_->h() + 3, full - 20, "Selected finding details");
        finding_detail_ = new Fl_Multiline_Output(left + 10, findings_y + findings_->h() + 24,
                                                   full - 20, detail_height);
        finding_detail_->align(FL_ALIGN_TOP_LEFT);
        finding_detail_->value("Select a finding to view its severity, package-relative path, related path, and explanation.");
        previous_button_ = make_button(left + 10, content_y + content_height - 38, 92, "Previous");
        next_button_ = make_button(left + 112, content_y + content_height - 38, 92, "Next");
        page_status_ = new Fl_Box(left + 214, content_y + content_height - 38,
                                  std::max(110, full - 234), 30, "No findings to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        page_status_->labelsize(11);
        previous_button_->deactivate(); next_button_->deactivate();
        results_page_->end();
        content_tabs_->end();

        analyze_button_ = make_button(left, y + height - 60, 160, "Run release preflight", true);
        cancel_button_ = make_button(left + 170, y + height - 60, 92, "Cancel");
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 274, y + height - 62, std::max(120, full - 274), 36,
            "Bounded defaults: 50,000 entries, depth 128, 5,000 findings; duplicate and architecture reads are capped.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(10);
        page_->end();
        parent_->end();

        bind(choose_button_, Action::choose_package, 0U);
        bind(analyze_button_, Action::analyze, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(previous_button_, Action::previous_page, 3U);
        bind(next_button_, Action::next_page, 4U);
        platform_choice_->callback(input_changed_callback, this);
        architecture_choice_->callback(input_changed_callback, this);
        version_input_->when(FL_WHEN_CHANGED); version_input_->callback(input_changed_callback, this);
        maximum_size_input_->when(FL_WHEN_CHANGED); maximum_size_input_->callback(input_changed_callback, this);
        for (auto* field : {runtime_libraries_, resources_, license_paths_, metadata_paths_}) {
            field->when(FL_WHEN_CHANGED); field->callback(input_changed_callback, this);
        }
    }

    static void finding_selection_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_finding();
    }

    void set_status(std::string_view message) {
        const auto safe = safe_display(message, 2048U);
        status_->copy_label(safe.c_str());
    }

    void clear_report() {
        report_.reset();
        page_index_ = 0U;
        findings_->clear();
        result_summary_->value("No complete package review is available.");
        finding_detail_->value("Select a finding to view its severity, package-relative path, related path, and explanation.");
        page_status_->copy_label("No findings to review.");
        update_paging();
    }

    void choose_package() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose an expanded application package folder");
        chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
        chooser.options(0);
        const int result = chooser.show();
        if (result != 0) {
            if (chooser.errmsg() != nullptr) set_status("The native folder picker could not be opened.");
            return;
        }
        const char* raw = chooser.filename();
        if (raw == nullptr || raw[0] == '\0') { set_status("Choose one expanded package folder."); return; }
        const std::string selected(raw);
        if (selected.size() > kMaximumRootPathBytes) {
            set_status("The selected package path exceeds the 16 KiB desktop path limit.");
            return;
        }
        try {
            auto path = std::filesystem::u8path(selected);
            if (path.empty() || is_remote_path(path)) {
                set_status("Choose a local package folder. Windows network paths are not accepted.");
                return;
            }
            package_root_ = std::move(path);
            const auto label = release_artifact_preflight_workspace_detail::package_selection_label(true);
            package_label_->copy_label(label.c_str());
            clear_report();
            set_status("Package selected. It will be inspected read-only when you run the preflight.");
        } catch (const std::exception&) {
            set_status("The selected package path could not be represented as UTF-8.");
        }
    }

    [[nodiscard]] std::optional<artifact::ReleaseArtifactPreflightOptions>
    collect_options(std::string& error) const {
        artifact::ReleaseArtifactPreflightOptions options;
        const int platform = platform_choice_->value();
        const int architecture = architecture_choice_->value();
        if (platform < 1 || platform > 3 || architecture < 1 || architecture > 4) {
            error = "Choose a target platform and architecture.";
            return std::nullopt;
        }
        options.platform = platform == 1 ? artifact::ReleaseArtifactPlatform::linux
                          : platform == 2 ? artifact::ReleaseArtifactPlatform::windows
                                          : artifact::ReleaseArtifactPlatform::macos;
        options.architecture = architecture == 1 ? artifact::ReleaseArtifactArchitecture::x86
                              : architecture == 2 ? artifact::ReleaseArtifactArchitecture::x86_64
                              : architecture == 3 ? artifact::ReleaseArtifactArchitecture::arm64
                                                  : artifact::ReleaseArtifactArchitecture::universal;
        if (options.architecture == artifact::ReleaseArtifactArchitecture::universal &&
            options.platform != artifact::ReleaseArtifactPlatform::macos) {
            error = "Universal architecture is available only for macOS packages.";
            return std::nullopt;
        }
        const char* raw_version = version_input_->value();
        options.expected_version = raw_version == nullptr ? std::string{} : std::string(raw_version);
        if (!parse_size_mib(*maximum_size_input_, options.maximum_package_size_bytes)) {
            error = "Package size threshold must be from 1 through 2,048 MiB.";
            return std::nullopt;
        }

        auto libraries = parse_lines(*runtime_libraries_, 10'000U, "Runtime libraries", error);
        auto resources = parse_lines(*resources_, 10'000U, "Required resources", error);
        auto licenses = parse_lines(*license_paths_, 10'000U, "Required licenses", error);
        auto metadata = parse_lines(*metadata_paths_, 100U, "Version metadata", error);
        if (!libraries || !resources || !licenses || !metadata) return std::nullopt;
        options.required_runtime_libraries = std::move(*libraries);
        options.required_resources = std::move(*resources);
        options.required_license_paths = std::move(*licenses);
        for (const auto& row : *metadata) {
            auto entry = parse_metadata_entry(row);
            if (!entry) {
                error = "Version metadata rows must use plain_text:path, json:path, or plist_xml:path.";
                return std::nullopt;
            }
            options.version_metadata.push_back(std::move(*entry));
        }
        if (options.version_metadata.empty()) {
            error = "Add at least one version metadata file with its format and relative path.";
            return std::nullopt;
        }

        options.maximum_entries = kDesktopMaximumEntries;
        options.maximum_depth = kDesktopMaximumDepth;
        options.maximum_findings = kDesktopMaximumFindings;
        options.maximum_duplicate_hash_bytes = kDesktopMaximumDuplicateHashBytes;
        options.maximum_duplicate_file_bytes = kDesktopMaximumDuplicateFileBytes;
        options.maximum_duplicate_comparisons = kDesktopMaximumDuplicateComparisons;
        options.maximum_duplicate_comparison_bytes = kDesktopMaximumDuplicateComparisonBytes;
        options.maximum_architecture_bytes = kDesktopMaximumArchitectureBytes;
        return options;
    }

    void start_analysis() {
        if (busy_) return;
        if (package_root_.empty()) { set_status("Select one expanded local package folder first."); return; }
        std::string error;
        auto options = collect_options(error);
        if (!options) { set_status(error); return; }
        maximum_package_size_bytes_ = options->maximum_package_size_bytes;
        const auto root = package_root_;
        clear_report();
        result_summary_->value("Package inspection is running. No partial report is shown.");
        content_tabs_->value(results_page_);
        set_busy(true);
        set_status("Inspecting the selected folder locally. Cancel is checked between package entries.");
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        try {
            worker_ = std::jthread([this, root, options = std::move(*options), token](std::stop_token thread_stop) {
                Completion completion;
                try {
                    const auto reviewed = release_artifact_preflight_workspace_detail::review_local_package(
                        root, options, token, thread_stop);
                    completion.error = reviewed.error;
                    completion.report = reviewed.report;
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "Package review stopped after an internal processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                  "Package preflight was canceled. No partial report is shown.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
            Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local package inspection worker could not be started.");
            result_summary_->value("No package report is available because the worker could not start.");
        }
    }

    void set_busy(bool busy) {
        busy_ = busy;
        choose_button_->activate();
        platform_choice_->activate(); architecture_choice_->activate();
        version_input_->activate(); maximum_size_input_->activate();
        runtime_libraries_->activate(); resources_->activate(); license_paths_->activate(); metadata_paths_->activate();
        analyze_button_->activate();
        if (busy) {
            choose_button_->deactivate(); platform_choice_->deactivate(); architecture_choice_->deactivate();
            version_input_->deactivate(); maximum_size_input_->deactivate();
            runtime_libraries_->deactivate(); resources_->deactivate(); license_paths_->deactivate(); metadata_paths_->deactivate();
            analyze_button_->deactivate(); cancel_button_->activate(); findings_->deactivate();
            previous_button_->deactivate(); next_button_->deactivate();
        } else {
            cancel_button_->deactivate(); findings_->activate(); update_paging();
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_package: choose_package(); break;
        case Action::analyze: start_analysis(); break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. Any current bounded file operation may finish before stopping.");
            }
            break;
        case Action::previous_page:
            if (!busy_ && page_index_ > 0U) { --page_index_; render_findings(); }
            break;
        case Action::next_page:
            if (!busy_ && page_index_ + 1U < page_count()) { ++page_index_; render_findings(); }
            break;
        }
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        if (!report_ || report_->findings.empty()) return 0U;
        return (report_->findings.size() + kFindingsPerPage - 1U) / kFindingsPerPage;
    }

    void update_paging() {
        const auto pages = page_count();
        if (busy_ || pages == 0U) {
            previous_button_->deactivate(); next_button_->deactivate();
            page_status_->copy_label("No findings to review.");
            return;
        }
        if (page_index_ == 0U) previous_button_->deactivate(); else previous_button_->activate();
        if (page_index_ + 1U >= pages) next_button_->deactivate(); else next_button_->activate();
        const std::size_t first = page_index_ * kFindingsPerPage + 1U;
        const std::size_t last = std::min(report_->findings.size(), first + kFindingsPerPage - 1U);
        page_status_->copy_label(("Showing findings " + std::to_string(first) + "–" +
                                  std::to_string(last) + " of " + std::to_string(report_->findings.size())).c_str());
    }

    [[nodiscard]] std::string finding_row(const artifact::ReleaseArtifactFinding& finding,
                                          std::size_t index) const {
        std::string row = "#" + std::to_string(index + 1U) + "  [" +
            std::string(artifact::to_string(finding.severity)) + "]  " +
            std::string(artifact::to_string(finding.kind)) + "  —  ";
        row.append(release_artifact_preflight_workspace_detail::package_relative_path_for_display(
            finding.relative_path));
        if (!finding.related_path.empty()) row.append("  ↔  ").append(
            release_artifact_preflight_workspace_detail::package_relative_path_for_display(finding.related_path));
        return truncate_utf8(std::move(row), kMaximumFindingRowBytes);
    }

    void render_findings() {
        findings_->clear();
        if (!report_ || report_->findings.empty()) {
            finding_detail_->value("No findings were emitted by the configured checks. This does not prove authenticity, signing, provenance, or complete compatibility.");
            update_paging();
            return;
        }
        const std::size_t first = page_index_ * kFindingsPerPage;
        const std::size_t last = std::min(report_->findings.size(), first + kFindingsPerPage);
        for (std::size_t index = first; index < last; ++index) {
            const auto row = finding_row(report_->findings[index], index);
            findings_->add(row.c_str());
        }
        findings_->value(1);
        show_selected_finding();
        update_paging();
    }

    void show_selected_finding() {
        if (!report_) return;
        const int selected = findings_->value();
        if (selected <= 0) return;
        const std::size_t index = page_index_ * kFindingsPerPage + static_cast<std::size_t>(selected - 1);
        if (index >= report_->findings.size()) return;
        const auto& finding = report_->findings[index];
        std::string detail = "Finding #" + std::to_string(index + 1U) + "\n";
        detail.append("Severity: ").append(artifact::to_string(finding.severity)).append("\n");
        detail.append("Check: ").append(artifact::to_string(finding.kind)).append("\n");
        detail.append("Package-relative path: ").append(
            release_artifact_preflight_workspace_detail::package_relative_path_for_display(finding.relative_path)).append("\n");
        if (!finding.related_path.empty()) {
            detail.append("Related package-relative path: ").append(
                release_artifact_preflight_workspace_detail::package_relative_path_for_display(finding.related_path)).append("\n");
        }
        detail.append("Explanation: ").append(safe_display(finding.message, 4096U));
        detail = truncate_utf8(std::move(detail), kMaximumDetailBytes);
        finding_detail_->value(detail.c_str());
    }

    [[nodiscard]] std::string summarize(const artifact::ReleaseArtifactPreflightReport& report) const {
        const auto errors = static_cast<std::size_t>(std::count_if(report.findings.begin(), report.findings.end(),
            [](const artifact::ReleaseArtifactFinding& finding) {
                return finding.severity == artifact::ReleaseArtifactFindingSeverity::error;
            }));
        const auto warnings = report.findings.size() - errors;
        std::string text = "Target: ";
        text.append(artifact::to_string(report.platform)).append(" / ")
            .append(artifact::to_string(report.architecture)).append("; expected version ")
            .append(safe_display(report.expected_version, 128U)).append(".\n");
        text.append("Scanned ").append(std::to_string(report.entries_scanned)).append(" entries ( ")
            .append(std::to_string(report.files_scanned)).append(" files, ")
            .append(std::to_string(report.directories_scanned)).append(" directories), package size ")
            .append(std::to_string(report.package_size_bytes)).append(" bytes. ")
            .append(std::to_string(errors)).append(" error finding(s), ")
            .append(std::to_string(warnings)).append(" warning finding(s).");
        if (report.scan_truncated) text.append(" Scan incomplete; absence checks may have been skipped.");
        if (report.findings_truncated) text.append(" Findings truncated.");
        if (report.duplicate_checks_truncated) text.append(" Duplicate checks incomplete.");
        if (report.architecture_checks_truncated) text.append(" Architecture checks incomplete.");
        text.append("\nNo PE Authenticode, Apple code-signature/notarization, Linux package-signature, checksum, provenance, or authenticity verification is performed.");
        text.append("\nCoverage limits: ").append(std::to_string(kDesktopMaximumEntries)).append(" entries, depth ")
            .append(std::to_string(kDesktopMaximumDepth)).append(", ")
            .append(std::to_string(kDesktopMaximumFindings)).append(" findings; duplicate hashing ")
            .append(std::to_string(kDesktopMaximumDuplicateHashBytes >> 20U)).append(" MiB, per file ")
            .append(std::to_string(kDesktopMaximumDuplicateFileBytes >> 20U)).append(" MiB, comparisons ")
            .append(std::to_string(kDesktopMaximumDuplicateComparisons)).append(" / ")
            .append(std::to_string(kDesktopMaximumDuplicateComparisonBytes >> 20U)).append(" MiB; architecture headers ")
            .append(std::to_string(kDesktopMaximumArchitectureBytes >> 20U)).append(" MiB total (4 KiB per file); package-size threshold ")
            .append(std::to_string(maximum_package_size_bytes_ >> 20U)).append(" MiB; version metadata: 100 files at most, 1 MiB each.");
        text.append("\nRuntime dependencies are not inferred; only explicit library basenames are checked. Resource and supplied license paths are exact relative paths. If no license paths are supplied, only root-level LICENSE, LICENSE.txt, COPYING, COPYING.txt, NOTICE, or NOTICE.txt names satisfy the default check; when paths are supplied, only those paths are checked.");
        text.append("\nVersion parsing reads a plain-text first line, a JSON string named version, or the supported plist version keys. Architecture recognition covers PE, ELF, and Mach-O headers; scripts and other binary types remain unclassified. Debug-artifact naming checks are heuristic.");
        for (const auto& limitation : report.limitations) {
            text.append("\n• ").append(safe_display(limitation, 2048U));
        }
        if (report.scan_truncated || report.findings_truncated || report.duplicate_checks_truncated ||
            report.architecture_checks_truncated) {
            text.append("\nA truncated or skipped check means this review is incomplete.");
        }
        return truncate_utf8(std::move(text), kMaximumDetailBytes);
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
            clear_report();
            const auto message = "Review incomplete — " +
                release_artifact_preflight_workspace_detail::public_review_error_message(completed->error->code) +
                " No partial report is shown.";
            result_summary_->value(safe_display(message).c_str());
            set_status("Review incomplete. No partial report is available.");
            return;
        }
        if (!completed->report) {
            clear_report();
            set_status("No complete package report was produced.");
            return;
        }
        report_ = std::move(completed->report);
        page_index_ = 0U;
        const auto summary = summarize(*report_);
        result_summary_->value(summary.c_str());
        render_findings();
        content_tabs_->value(results_page_);
        set_status("Review complete. Check findings and scan coverage; this is not a signature or authenticity check.");
        page_->redraw();
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Tabs* content_tabs_{};
    Fl_Group* profile_page_{};
    Fl_Group* results_page_{};
    Fl_Box* package_label_{};
    Fl_Box* status_{};
    Fl_Box* page_status_{};
    Fl_Choice* platform_choice_{};
    Fl_Choice* architecture_choice_{};
    Fl_Input* version_input_{};
    Fl_Int_Input* maximum_size_input_{};
    Fl_Multiline_Input* runtime_libraries_{};
    Fl_Multiline_Input* resources_{};
    Fl_Multiline_Input* license_paths_{};
    Fl_Multiline_Input* metadata_paths_{};
    Fl_Browser* findings_{};
    Fl_Multiline_Output* finding_detail_{};
    Fl_Multiline_Output* result_summary_{};
    Fl_Button* choose_button_{};
    Fl_Button* analyze_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    std::array<ActionContext, 5U> contexts_{};
    std::filesystem::path package_root_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    std::optional<artifact::ReleaseArtifactPreflightReport> report_;
    std::uintmax_t maximum_package_size_bytes_{2ULL << 30U};
    std::size_t page_index_{};
    bool busy_{};
};

ReleaseArtifactPreflightWorkspace::ReleaseArtifactPreflightWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

ReleaseArtifactPreflightWorkspace::~ReleaseArtifactPreflightWorkspace() = default;

} // namespace nudglet::desktop
