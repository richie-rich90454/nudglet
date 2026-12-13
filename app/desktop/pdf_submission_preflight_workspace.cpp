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

#include "pdf_submission_preflight_workspace.h"

#include "nudglet/diagnostics/pdf_submission_preflight.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Scroll.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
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

#include <nlohmann/json.hpp>

namespace nudglet::desktop {
namespace {

namespace pdf = nudglet::diagnostics;
using json = nlohmann::json;

constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kMaximumProfileJsonBytes = 64U << 10U;
constexpr std::size_t kMaximumPlacementsTextBytes = 128U << 10U;

enum class Action { choose_pdf, analyze, cancel, previous_page, next_page };
struct ActionContext { void* owner{}; Action action{}; };

struct Completion {
    std::optional<pdf::PdfSubmissionPreflightReport> report;
    std::string status;
};

[[nodiscard]] std::string safe_text(std::string_view text, std::size_t maximum = 700U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 12U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA9", "\\u2069"},
    }};
    std::string result;
    result.reserve(std::min(text.size(), maximum));
    for (std::size_t offset = 0U; offset < text.size() && result.size() < maximum;) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (text.size() - offset >= sequence.size() && text.substr(offset, sequence.size()) == sequence) {
                result.append(replacement);
                offset += sequence.size();
                escaped = true;
                break;
            }
        }
        if (escaped) continue;
        const auto byte = static_cast<unsigned char>(text[offset++]);
        if (byte < 0x20U || byte == 0x7fU || byte == '@') {
            static constexpr char hex[] = "0123456789ABCDEF";
            result.append("\\x").push_back(hex[byte >> 4U]);
            result.push_back(hex[byte & 0x0fU]);
        } else {
            result.push_back(static_cast<char>(byte));
        }
    }
    if (result.size() >= maximum && text.size() > result.size()) result.append("...");
    return result;
}

[[nodiscard]] std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n'))
        text.remove_prefix(1U);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n'))
        text.remove_suffix(1U);
    return text;
}

[[nodiscard]] bool parse_unsigned(std::string_view text, std::uint64_t minimum,
                                  std::uint64_t maximum, std::uint64_t& value) noexcept {
    text = trim(text);
    if (text.empty()) return false;
    std::uint64_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed < minimum || parsed > maximum)
        return false;
    value = parsed;
    return true;
}

[[nodiscard]] bool parse_optional_unsigned(const Fl_Input& input, std::uint64_t maximum,
                                           std::optional<std::uint64_t>& output) noexcept {
    const std::string_view text(input.value() == nullptr ? "" : input.value());
    if (trim(text).empty()) { output.reset(); return true; }
    std::uint64_t parsed{};
    if (!parse_unsigned(text, 0U, maximum, parsed)) return false;
    output = parsed;
    return true;
}

[[nodiscard]] bool parse_finite_double(std::string_view text, double minimum,
                                       double maximum, double& value) noexcept {
    text = trim(text);
    if (text.empty()) return false;
    double parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed,
                                               std::chars_format::general);
    if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(parsed) ||
        parsed < minimum || parsed > maximum) return false;
    value = parsed;
    return true;
}

[[nodiscard]] bool parse_optional_double(const Fl_Input& input, double minimum, double maximum,
                                         std::optional<double>& output) noexcept {
    const std::string_view text(input.value() == nullptr ? "" : input.value());
    if (trim(text).empty()) { output.reset(); return true; }
    double parsed{};
    if (!parse_finite_double(text, minimum, maximum, parsed)) return false;
    output = parsed;
    return true;
}

[[nodiscard]] std::vector<std::string> parse_csv(const Fl_Input& input, std::size_t maximum_entries,
                                                  bool& valid) {
    std::vector<std::string> result;
    valid = true;
    std::string_view text(input.value() == nullptr ? "" : input.value());
    if (text.size() > 16U * 1024U) { valid = false; return result; }
    while (!text.empty()) {
        const auto comma = text.find(',');
        auto value = trim(text.substr(0U, comma));
        if (!value.empty()) {
            if (result.size() >= maximum_entries || value.size() > 64U) { valid = false; return {}; }
            if (std::find(result.begin(), result.end(), value) != result.end()) { valid = false; return {}; }
            result.emplace_back(value);
        }
        if (comma == std::string_view::npos) break;
        text.remove_prefix(comma + 1U);
    }
    return result;
}

[[nodiscard]] std::optional<pdf::PdfSubmissionColorSpace> color_space_from_string(std::string_view value) {
    constexpr std::array<std::pair<std::string_view, pdf::PdfSubmissionColorSpace>, 10U> values{{
        {"device_gray", pdf::PdfSubmissionColorSpace::device_gray},
        {"device_rgb", pdf::PdfSubmissionColorSpace::device_rgb},
        {"device_cmyk", pdf::PdfSubmissionColorSpace::device_cmyk},
        {"icc_based", pdf::PdfSubmissionColorSpace::icc_based},
        {"indexed", pdf::PdfSubmissionColorSpace::indexed},
        {"separation", pdf::PdfSubmissionColorSpace::separation},
        {"device_n", pdf::PdfSubmissionColorSpace::device_n},
        {"pattern", pdf::PdfSubmissionColorSpace::pattern},
        {"stencil_mask", pdf::PdfSubmissionColorSpace::stencil_mask},
        {"unknown", pdf::PdfSubmissionColorSpace::unknown},
    }};
    const auto found = std::find_if(values.begin(), values.end(), [value](const auto& entry) {
        return entry.first == value;
    });
    if (found == values.end()) return std::nullopt;
    return found->second;
}

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    // POSIX mounted remote filesystems are not identifiable through a portable standard API.
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::optional<std::vector<std::byte>> read_pdf(
    const std::filesystem::path& path, std::stop_token token, std::string& error_text) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        error_text = "Choose an ordinary local PDF file. Symbolic links are not followed.";
        return std::nullopt;
    }
    if (is_remote_path(path)) {
        error_text = "Network paths are not accepted; choose a file on a local drive.";
        return std::nullopt;
    }
    const auto size = std::filesystem::file_size(path, error);
    if (error || size > pdf::kPdfSubmissionPreflightMaximumInputBytes) {
        error_text = "The PDF exceeds the fixed 32 MiB inspection limit.";
        return std::nullopt;
    }
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        error_text = "The selected PDF could not be opened for local reading.";
        return std::nullopt;
    }
    std::vector<std::byte> bytes;
    bytes.reserve(static_cast<std::size_t>(size));
    std::array<char, kReadChunkBytes> chunk{};
    while (stream) {
        if (token.stop_requested()) {
            error_text = "PDF preflight was canceled while reading the file.";
            return std::nullopt;
        }
        stream.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        const auto count = stream.gcount();
        if (count <= 0) break;
        if (static_cast<std::uint64_t>(count) >
            pdf::kPdfSubmissionPreflightMaximumInputBytes - bytes.size()) {
            error_text = "The PDF grew beyond the fixed 32 MiB inspection limit while being read.";
            return std::nullopt;
        }
        const auto* first = reinterpret_cast<const std::byte*>(chunk.data());
        bytes.insert(bytes.end(), first, first + count);
    }
    if (!stream.eof()) {
        error_text = "The selected PDF could not be read completely.";
        return std::nullopt;
    }
    return bytes;
}

[[nodiscard]] std::string readiness_text(pdf::PdfSubmissionReadiness value) {
    switch (value) {
    case pdf::PdfSubmissionReadiness::ready: return "READY";
    case pdf::PdfSubmissionReadiness::not_ready: return "NOT READY";
    case pdf::PdfSubmissionReadiness::incomplete: return "INCOMPLETE";
    }
    return "INCOMPLETE";
}

[[nodiscard]] std::string orientation_text(pdf::PdfSubmissionOrientation value) {
    switch (value) {
    case pdf::PdfSubmissionOrientation::portrait: return "portrait";
    case pdf::PdfSubmissionOrientation::landscape: return "landscape";
    case pdf::PdfSubmissionOrientation::square: return "square";
    }
    return "unknown";
}

[[nodiscard]] std::string format_number(double value) {
    std::array<char, 64U> buffer{};
    const auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value,
                                             std::chars_format::general, 7);
    if (error != std::errc{}) return "unavailable";
    return std::string(buffer.data(), end);
}

} // namespace

class PdfSubmissionPreflightWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) { worker_.request_stop(); worker_.join(); }
        for (auto* context : contexts_) delete context;
        if (page_ != nullptr && parent_ != nullptr) { parent_->remove(page_); delete page_; }
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->perform(context->action);
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        std::optional<Completion> completed;
        {
            std::lock_guard lock(self->mutex_);
            if (self->completion_) {
                completed = std::move(self->completion_);
                self->completion_.reset();
            }
        }
        if (completed) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->set_controls(true);
            self->set_status(completed->status);
            if (completed->report) {
                self->report_ = std::move(*completed->report);
                self->refresh_report();
                self->workspace_tabs_->value(self->report_tab_);
            } else {
                self->report_.reset();
                self->clear_report(completed->status);
            }
        }
        if (self->busy_) Fl::repeat_timeout(kPollSeconds, poll_callback, self);
    }

private:
    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 14;
        const int full = std::max(160, width - 28);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "PDF Submission Preflight");
        page_->begin();
        auto* title = new Fl_Box(left, y + 8, full, 28, "PDF Submission Preflight");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 38,
            "Read-only local review of page geometry, fonts, image resources, PDF version and metadata fields. Signature structure is not cryptographic validation; PDF/A is never certified here.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        choose_pdf_ = add_button(left, y + 78, 160, "Choose local PDF…", Action::choose_pdf, false);
        selected_label_ = new Fl_Box(left + 170, y + 78, std::max(110, full - 170), 30, "No PDF selected");
        selected_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        selected_label_->labelsize(11);
        analyze_ = add_button(left, y + 112, 160, "Run submission preflight", Action::analyze, true);
        cancel_ = add_button(left + 168, y + 112, 84, "Cancel", Action::cancel, false);
        cancel_->deactivate();
        status_ = new Fl_Box(left + 264, y + 112, std::max(100, full - 264), 34, "Choose a PDF to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        workspace_tabs_ = new Fl_Tabs(left, y + 151, full, std::max(180, height - 163));
        workspace_tabs_->begin();
        profile_tab_ = new Fl_Group(left, y + 174, full, std::max(150, height - 186), "Profile");
        profile_tab_->begin();
        build_profile_controls(left, y + 174, full, height - 186);
        profile_tab_->end();
        report_tab_ = new Fl_Group(left, y + 174, full, std::max(150, height - 186), "Report");
        report_tab_->begin();
        build_report_controls(left, y + 174, full, height - 186);
        report_tab_->end();
        workspace_tabs_->end();
        page_->end();
        parent_->end();
        set_controls(true);
        clear_report("No PDF has been analyzed.");
        workspace_tabs_->value(profile_tab_);
    }

    void build_profile_controls(int x, int y, int width, int height) {
        profile_scroll_ = new Fl_Scroll(x, y, width, std::max(140, height));
        profile_scroll_->begin();
        auto* help = new Fl_Box(x + 10, y + 6, width - 24, 38,
            "Edit the review rules, then run the preflight. Empty limits are not enforced. Image placements are optional caller-measured evidence; see the format note below.");
        help->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        help->labelsize(11);

        profile_id_ = add_input(x + 10, y + 50, std::max(180, width - 24), 42, "Profile ID", "generic-submission");
        const int half = std::max(120, (width - 46) / 2);
        minimum_file_size_ = add_input(x + 10, y + 98, half, 42, "Minimum file size (bytes)", "");
        maximum_file_size_ = add_input(x + 22 + half, y + 98, half, 42, "Maximum file size (bytes)", "");
        minimum_pages_ = add_input(x + 10, y + 146, half, 42, "Minimum pages", "1");
        maximum_pages_ = add_input(x + 22 + half, y + 146, half, 42, "Maximum pages", "500");

        const int quarter = std::max(92, (width - 54) / 4);
        min_width_ = add_input(x + 10, y + 194, quarter, 42, "Min width (pt)", "");
        max_width_ = add_input(x + 22 + quarter, y + 194, quarter, 42, "Max width (pt)", "");
        min_height_ = add_input(x + 34 + 2 * quarter, y + 194, quarter, 42, "Min height (pt)", "");
        max_height_ = add_input(x + 46 + 3 * quarter, y + 194, quarter, 42, "Max height (pt)", "");

        auto* orientation_label = new Fl_Box(x + 10, y + 242, 138, 26, "Allowed orientations");
        orientation_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        portrait_ = new Fl_Check_Button(x + 150, y + 242, 104, 26, "Portrait");
        landscape_ = new Fl_Check_Button(x + 254, y + 242, 110, 26, "Landscape");
        square_ = new Fl_Check_Button(x + 364, y + 242, 86, 26, "Square");
        portrait_->value(1); landscape_->value(1);

        pdf_versions_ = add_input(x + 10, y + 272, std::max(180, width - 24), 42,
            "Allowed PDF versions (comma-separated; blank allows any)", "1.4, 1.5, 1.6, 1.7, 2.0");
        require_fonts_ = new Fl_Check_Button(x + 10, y + 320, 180, 26, "Require embedded fonts");
        minimum_image_dpi_ = add_input(x + 220, y + 314, std::max(130, width / 3), 42,
            "Minimum effective image DPI", "");
        require_xmp_ = new Fl_Check_Button(x + std::max(370, width / 2), y + 320,
            std::max(150, width / 2 - 25), 26, "Require XMP metadata");

        allowed_color_spaces_ = add_input(x + 10, y + 362, std::max(180, width - 24), 42,
            "Allowed image color spaces (comma-separated; blank allows any)", "");
        required_properties_ = add_multiline_input(x + 10, y + 410, std::max(180, width - 24), 92,
            "Required Info properties (JSON array; values are never shown in the report)",
            "[\n  {\"name\": \"Title\"}\n]");

        signature_policy_ = new Fl_Choice(x + 10, y + 510, std::max(200, width / 2 - 18), 28,
            "Signature policy");
        signature_policy_->align(FL_ALIGN_TOP_LEFT);
        signature_policy_->add("Unrestricted");
        signature_policy_->add("Require a signature field");
        signature_policy_->add("Require structurally valid signature");
        signature_policy_->add("Forbid signatures");
        signature_policy_->value(0);
        required_pdfa_ = add_input(x + std::max(225, width / 2 + 8), y + 510,
            std::max(140, width / 2 - 20), 42, "Required PDF/A level (reported unverified)", "");

        image_placements_ = add_multiline_input(x + 10, y + 558, std::max(180, width - 24), 130,
            "Optional image placement evidence (JSON array; supplied measurements are not verified)", "[]");
        auto* placement_help = new Fl_Box(x + 10, y + 692, std::max(180, width - 24), 42,
            "Each placement follows the CLI schema: page/object/generation, minimum displayed width and height in points, occurrence count, all_occurrences_accounted_for, and evidence_source_id. QPDF resource dictionaries do not expose the page transform needed to calculate this automatically.");
        placement_help->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        placement_help->labelsize(10);
        auto* caps = new Fl_Box(x + 10, y + 738, std::max(180, width - 24), 38,
            "Hard limits: 32 MiB input, 10,000 pages, 100,000 tree nodes, 20,000 images, 40,000 placements, and 512 findings. Profile file values and expected metadata remain in this form only.");
        caps->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        caps->labelsize(10);
        auto* bottom = new Fl_Box(x + 10, y + 782, 2, 2, "");
        (void)bottom;
        profile_scroll_->end();
        profile_scroll_->type(Fl_Scroll::VERTICAL);
        (void)height;
    }

    void build_report_controls(int x, int y, int width, int height) {
        readiness_ = new Fl_Box(x + 10, y + 6, std::max(100, width - 20), 32, "INCOMPLETE — no report");
        readiness_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        readiness_->labelfont(FL_BOLD);
        readiness_->labelsize(14);
        summary_ = new Fl_Multiline_Output(x + 10, y + 40, std::max(120, width - 20), 104,
            "Coverage summary (document metadata values are hidden)");
        summary_->align(FL_ALIGN_TOP_LEFT);
        summary_->value("No PDF has been analyzed. No local path or document metadata values are shown in this workspace.");

        report_tabs_ = new Fl_Tabs(x + 10, y + 150, std::max(120, width - 20), std::max(110, height - 160));
        report_tabs_->begin();
        findings_tab_ = new Fl_Group(x + 10, y + 172, std::max(120, width - 20), std::max(90, height - 182), "Findings");
        findings_tab_->begin();
        findings_ = new Fl_Browser(x + 16, y + 178, std::max(108, width - 32), std::max(70, height - 252));
        findings_->textsize(11);
        previous_ = add_button(x + 16, y + height - 62, 96, "Previous", Action::previous_page, false);
        page_label_ = new Fl_Box(x + 120, y + height - 62, std::max(100, width - 244), 30, "No findings loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_ = add_button(x + width - 116, y + height - 62, 100, "Next", Action::next_page, false);
        findings_tab_->end();
        pages_tab_ = new Fl_Group(x + 10, y + 172, std::max(120, width - 20), std::max(90, height - 182), "Pages");
        pages_tab_->begin();
        pages_ = new Fl_Browser(x + 16, y + 178, std::max(108, width - 32), std::max(70, height - 194));
        pages_->textsize(11);
        pages_tab_->end();
        images_tab_ = new Fl_Group(x + 10, y + 172, std::max(120, width - 20), std::max(90, height - 182), "Images");
        images_tab_->begin();
        images_ = new Fl_Browser(x + 16, y + 178, std::max(108, width - 32), std::max(70, height - 194));
        images_->textsize(11);
        images_tab_->end();
        report_tabs_->end();
        report_tabs_->value(findings_tab_);
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary) {
        auto* button = new Fl_Button(x, y, width, 30, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto* context = new ActionContext{this, action};
        contexts_.push_back(context);
        button->callback(action_callback, context);
        return button;
    }

    Fl_Input* add_input(int x, int y, int width, int height, const char* label, const char* initial) {
        auto* input = new Fl_Input(x, y, width, height, label);
        input->align(FL_ALIGN_TOP_LEFT);
        input->maximum_size(4096);
        input->value(initial);
        profile_controls_.push_back(input);
        return input;
    }

    Fl_Multiline_Input* add_multiline_input(int x, int y, int width, int height,
                                             const char* label, const char* initial) {
        auto* input = new Fl_Multiline_Input(x, y, width, height, label);
        input->align(FL_ALIGN_TOP_LEFT);
        input->maximum_size(static_cast<int>(kMaximumPlacementsTextBytes));
        input->value(initial);
        profile_controls_.push_back(input);
        return input;
    }

    void set_status(std::string_view text) {
        const auto label = "Status: " + safe_text(text, 250U);
        status_->copy_label(label.c_str());
    }

    void set_controls(bool active) {
        for (auto* control : profile_controls_) {
            if (active) control->activate(); else control->deactivate();
        }
        for (auto* widget : {static_cast<Fl_Widget*>(choose_pdf_), static_cast<Fl_Widget*>(analyze_)}) {
            if (active) widget->activate(); else widget->deactivate();
        }
        for (auto* widget : {static_cast<Fl_Widget*>(portrait_), static_cast<Fl_Widget*>(landscape_),
                             static_cast<Fl_Widget*>(square_), static_cast<Fl_Widget*>(require_fonts_),
                             static_cast<Fl_Widget*>(require_xmp_), static_cast<Fl_Widget*>(signature_policy_)}) {
            if (active) widget->activate(); else widget->deactivate();
        }
        if (active) cancel_->deactivate(); else cancel_->activate();
    }

    void choose_pdf() {
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose a local PDF for submission preflight");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(0);
        chooser.filter("PDF documents\t*.pdf\nAll files\t*");
        const int result = chooser.show();
        if (result != 0) {
            if (result < 0) set_status("The native PDF picker could not open.");
            return;
        }
        if (chooser.filename() == nullptr) return;
        const std::string path_text(chooser.filename());
        if (path_text.size() > kMaximumPathBytes) {
            set_status("The selected local path exceeds the supported path length.");
            return;
        }
        try { selected_path_ = std::filesystem::u8path(path_text); }
        catch (const std::exception&) {
            selected_path_.clear();
            set_status("The selected path could not be represented safely.");
            return;
        }
        selected_label_->copy_label("PDF selected (local path hidden)");
        report_.reset();
        clear_report("PDF selected. Edit the preflight profile, then run the analysis.");
        set_status("PDF selected. The source remains read-only.");
    }

    [[nodiscard]] bool build_profile(pdf::PdfSubmissionPreflightProfile& profile,
                                     std::vector<pdf::PdfSubmissionImagePlacementEvidence>& placements,
                                     std::string& error) const {
        const std::string_view profile_id(profile_id_->value() == nullptr ? "" : profile_id_->value());
        if (trim(profile_id).empty() || profile_id.size() > 128U) {
            error = "Enter a profile ID of 1–128 bytes.";
            return false;
        }
        profile.profile_id.assign(trim(profile_id));

        std::optional<std::uint64_t> min_file, max_file, min_pages, max_pages;
        if (!parse_optional_unsigned(*minimum_file_size_, 1ULL << 40U, min_file) ||
            !parse_optional_unsigned(*maximum_file_size_, 1ULL << 40U, max_file) ||
            !parse_optional_unsigned(*minimum_pages_, pdf::kPdfSubmissionPreflightMaximumPages, min_pages) ||
            !parse_optional_unsigned(*maximum_pages_, pdf::kPdfSubmissionPreflightMaximumPages, max_pages)) {
            error = "File-size limits must be 0–1 TiB and page limits must be 0–10,000; leave a field empty for no limit.";
            return false;
        }
        if ((min_file && max_file && *min_file > *max_file) ||
            (min_pages && max_pages && *min_pages > *max_pages)) {
            error = "Each minimum limit must be no greater than its corresponding maximum.";
            return false;
        }
        if (min_file) profile.minimum_file_size_bytes = *min_file;
        if (max_file) profile.maximum_file_size_bytes = *max_file;
        if (min_pages) profile.minimum_page_count = static_cast<std::uint32_t>(*min_pages);
        if (max_pages) profile.maximum_page_count = static_cast<std::uint32_t>(*max_pages);

        const std::array<const Fl_Input*, 4U> dimension_inputs{{min_width_, max_width_, min_height_, max_height_}};
        std::array<std::optional<double>, 4U> dimensions;
        for (std::size_t index = 0U; index < dimension_inputs.size(); ++index) {
            if (!parse_optional_double(*dimension_inputs[index], 0.0,
                    pdf::kPdfSubmissionPreflightMaximumPageDimensionPoints, dimensions[index])) {
                error = "Page dimensions must be finite numbers from 0 to 14,400 points; leave all four empty to skip dimension bounds.";
                return false;
            }
        }
        const auto any_dimension = std::any_of(dimensions.begin(), dimensions.end(), [](const auto& value) { return value.has_value(); });
        if (any_dimension) {
            if (std::any_of(dimensions.begin(), dimensions.end(), [](const auto& value) { return !value.has_value(); })) {
                error = "Enter all four page-dimension bounds or leave all four empty.";
                return false;
            }
            pdf::PdfSubmissionDimensionBounds bounds{*dimensions[0], *dimensions[1], *dimensions[2], *dimensions[3]};
            if (bounds.minimum_width_points > bounds.maximum_width_points ||
                bounds.minimum_height_points > bounds.maximum_height_points) {
                error = "Page minimum dimensions must not exceed their maximums.";
                return false;
            }
            profile.page_dimension_bounds = bounds;
        }

        if (portrait_->value()) profile.allowed_orientations.push_back(pdf::PdfSubmissionOrientation::portrait);
        if (landscape_->value()) profile.allowed_orientations.push_back(pdf::PdfSubmissionOrientation::landscape);
        if (square_->value()) profile.allowed_orientations.push_back(pdf::PdfSubmissionOrientation::square);
        bool valid_list{};
        const auto versions = parse_csv(*pdf_versions_, pdf::kPdfSubmissionPreflightMaximumProfileEntries, valid_list);
        if (!valid_list) { error = "Allowed PDF versions must be unique comma-separated entries (maximum 128)."; return false; }
        profile.allowed_pdf_versions = versions;
        profile.require_embedded_fonts = require_fonts_->value() != 0;
        std::optional<double> minimum_dpi;
        if (!parse_optional_double(*minimum_image_dpi_, std::numeric_limits<double>::min(),
                                   pdf::kPdfSubmissionPreflightMaximumDpi, minimum_dpi)) {
            error = "Minimum image DPI must be a finite number greater than zero and no more than 100,000.";
            return false;
        }
        profile.minimum_image_dpi = minimum_dpi;
        const auto color_names = parse_csv(*allowed_color_spaces_, pdf::kPdfSubmissionPreflightMaximumProfileEntries, valid_list);
        if (!valid_list) { error = "Allowed color spaces must be unique comma-separated entries (maximum 128)."; return false; }
        for (const auto& name : color_names) {
            const auto color = color_space_from_string(name);
            if (!color) { error = "An allowed image color-space name is unsupported."; return false; }
            profile.allowed_image_color_spaces.push_back(*color);
        }

        const std::string_view properties_text(required_properties_->value() == nullptr ? "" : required_properties_->value());
        if (properties_text.size() > kMaximumProfileJsonBytes) {
            error = "The required-property JSON exceeds its 64 KiB limit.";
            return false;
        }
        json properties;
        try { properties = json::parse(properties_text); }
        catch (const json::exception&) { error = "Required Info properties must be a valid JSON array."; return false; }
        if (!properties.is_array() || properties.size() > pdf::kPdfSubmissionPreflightMaximumProfileEntries) {
            error = "Required Info properties must be a JSON array with at most 128 entries.";
            return false;
        }
        for (const auto& item : properties) {
            if (!item.is_object() || item.size() > 2U || !item.contains("name") || !item["name"].is_string() ||
                [&] {
                    for (const auto& entry : item.items()) {
                        if (entry.key() != "name" && entry.key() != "expected_text_value") return true;
                    }
                    return false;
                }() ||
                (item.contains("expected_text_value") && !item["expected_text_value"].is_string())) {
                error = "Each required property needs a string name and optional string expected_text_value.";
                return false;
            }
            pdf::PdfSubmissionRequiredProperty property;
            property.name = item["name"].get<std::string>();
            if (item.contains("expected_text_value")) property.expected_text_value = item["expected_text_value"].get<std::string>();
            profile.required_info_properties.push_back(std::move(property));
        }
        profile.require_xmp_metadata = require_xmp_->value() != 0;
        switch (signature_policy_->value()) {
        case 0: profile.signature_policy = pdf::PdfSubmissionSignaturePolicy::unrestricted; break;
        case 1: profile.signature_policy = pdf::PdfSubmissionSignaturePolicy::require_signature; break;
        case 2: profile.signature_policy = pdf::PdfSubmissionSignaturePolicy::require_structurally_valid_signature; break;
        case 3: profile.signature_policy = pdf::PdfSubmissionSignaturePolicy::forbid_signature; break;
        default: error = "Choose a valid signature policy."; return false;
        }
        const std::string_view pdfa(required_pdfa_->value() == nullptr ? "" : required_pdfa_->value());
        if (!trim(pdfa).empty()) {
            if (trim(pdfa).size() > 32U) { error = "The requested PDF/A label must be no more than 32 bytes."; return false; }
            profile.required_pdfa_conformance = std::string(trim(pdfa));
        }

        const std::string_view placement_text(image_placements_->value() == nullptr ? "" : image_placements_->value());
        if (placement_text.size() > kMaximumPlacementsTextBytes) {
            error = "Image-placement JSON exceeds its 128 KiB limit.";
            return false;
        }
        json placement_values;
        try { placement_values = json::parse(placement_text); }
        catch (const json::exception&) { error = "Image placement evidence must be a valid JSON array."; return false; }
        if (!placement_values.is_array() || placement_values.size() > pdf::kPdfSubmissionPreflightMaximumImagePlacements) {
            error = "Image placement evidence must be a JSON array with at most 40,000 entries.";
            return false;
        }
        const std::array<std::string_view, 8U> placement_keys{{
            "image_object_number", "image_generation", "page_number", "minimum_display_width_points",
            "minimum_display_height_points", "occurrence_count", "all_occurrences_accounted_for", "evidence_source_id"}};
        for (const auto& item : placement_values) {
            if (!item.is_object() || item.size() != placement_keys.size()) {
                error = "Each placement entry must contain exactly the eight CLI placement fields.";
                return false;
            }
            for (const auto key : placement_keys) {
                if (!item.contains(std::string(key))) { error = "An image placement is missing a required field."; return false; }
            }
            const auto read_integer = [&](std::string_view key, std::uint64_t maximum, std::uint64_t& value) {
                const auto& source = item[std::string(key)];
                if (!source.is_number_integer() && !source.is_number_unsigned()) return false;
                try {
                    if (source.is_number_integer() && source.get<std::int64_t>() < 0) return false;
                    value = source.get<std::uint64_t>();
                    return value <= maximum;
                } catch (const json::exception&) { return false; }
            };
            std::uint64_t object{}, generation{}, page{}, occurrence_count{};
            if (!read_integer("image_object_number", static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()), object) || object == 0U ||
                !read_integer("image_generation", static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()), generation) ||
                !read_integer("page_number", pdf::kPdfSubmissionPreflightMaximumPages, page) || page == 0U ||
                !read_integer("occurrence_count", 1'000'000U, occurrence_count) || occurrence_count == 0U ||
                !item["all_occurrences_accounted_for"].is_boolean() || !item["evidence_source_id"].is_string()) {
                error = "An image placement has invalid IDs, page, occurrence count, or coverage values.";
                return false;
            }
            const auto read_json_number = [&](std::string_view key, double& value) {
                const auto& source = item[std::string(key)];
                if (!source.is_number()) return false;
                try { value = source.get<double>(); }
                catch (const json::exception&) { return false; }
                return std::isfinite(value) && value > 0.0 && value <= pdf::kPdfSubmissionPreflightMaximumPageDimensionPoints;
            };
            pdf::PdfSubmissionImagePlacementEvidence evidence;
            evidence.image_object_number = static_cast<std::int32_t>(object);
            evidence.image_generation = static_cast<std::int32_t>(generation);
            evidence.page_number = static_cast<std::size_t>(page);
            evidence.occurrence_count = static_cast<std::size_t>(occurrence_count);
            evidence.all_occurrences_accounted_for = item["all_occurrences_accounted_for"].get<bool>();
            evidence.evidence_source_id = item["evidence_source_id"].get<std::string>();
            if (evidence.evidence_source_id.size() > pdf::kPdfSubmissionPreflightMaximumResourcePathBytes ||
                !read_json_number("minimum_display_width_points", evidence.minimum_display_width_points) ||
                !read_json_number("minimum_display_height_points", evidence.minimum_display_height_points)) {
                error = "An image placement has invalid dimensions or an overlong evidence source ID.";
                return false;
            }
            placements.push_back(std::move(evidence));
        }
        return true;
    }

    void analyze() {
        if (selected_path_.empty()) { set_status("Choose a local PDF first; its path stays hidden."); return; }
        pdf::PdfSubmissionPreflightProfile profile;
        std::vector<pdf::PdfSubmissionImagePlacementEvidence> placements;
        std::string profile_error;
        if (!build_profile(profile, placements, profile_error)) { set_status(profile_error); return; }
        report_.reset();
        clear_report("Preflight is running. Core analysis is read-only; no PDF is modified.");
        const auto path = selected_path_;
        launch([path, profile = std::move(profile), placements = std::move(placements)](std::stop_token token) mutable {
            std::string read_error;
            auto bytes = read_pdf(path, token, read_error);
            if (!bytes) return Completion{{}, std::move(read_error)};
            if (token.stop_requested()) return Completion{{}, "PDF preflight was canceled before structural analysis."};
            auto result = pdf::inspect_pdf_submission(*bytes, profile, placements, {}, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                if (error->code == nudglet::OperationErrorCode::cancelled)
                    return Completion{{}, "PDF preflight was canceled. No partial report is shown."};
                return Completion{{}, "PDF inspection could not complete. The source was not changed."};
            }
            return Completion{std::get<pdf::PdfSubmissionPreflightReport>(std::move(result)), "PDF preflight completed. Review readiness and coverage."};
        }, "Reading the local PDF and checking its profile within hard limits…");
    }

    template <typename Work>
    void launch(Work work, std::string_view status) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
        }
        busy_ = true;
        set_controls(false);
        set_status(status);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token token) mutable {
            Completion result;
            try { result = work(token); }
            catch (const std::exception&) { result = {{}, "PDF preflight ended after an internal processing error."}; }
            catch (...) { result = {{}, "PDF preflight ended after an internal processing error."}; }
            {
                std::lock_guard lock(mutex_);
                completion_ = std::move(result);
            }
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void clear_report(std::string_view message) {
        readiness_->copy_label("INCOMPLETE — no complete report available");
        summary_->value(std::string(message).c_str());
        findings_->clear();
        pages_->clear();
        images_->clear();
        previous_->deactivate();
        next_->deactivate();
        page_label_->copy_label("No findings loaded");
    }

    void refresh_report() {
        if (!report_) { clear_report("No complete report is available."); return; }
        const auto& report = *report_;
        const auto readiness = readiness_text(report.readiness);
        const std::string readiness_label = readiness + " — result from the configured checks";
        readiness_->copy_label(readiness_label.c_str());

        std::string summary;
        summary.append("Profile: ").append(safe_text(report.profile_id, 128U));
        summary.append("\nInput size: ").append(std::to_string(report.input_bytes)).append(" bytes");
        summary.append("\nPDF version: ").append(safe_text(report.pdf_version, 16U));
        summary.append("\nPages: ").append(std::to_string(report.page_count));
        summary.append("\nFont embedding: ").append(std::to_string(report.embedded_font_use_count)).append(" embedded uses / ")
            .append(std::to_string(report.font_use_count)).append(" uses; evidence ")
            .append(report.font_embedding_evidence_complete ? "complete" : "incomplete");
        summary.append("\nImages: ").append(std::to_string(report.image_count));
        summary.append("\nInfo metadata: ").append(report.info_dictionary_inspected ? "inspected (field names and values hidden)" : "not fully inspected");
        summary.append("; XMP: ").append(report.xmp_metadata_present ? "present" : "not observed");
        summary.append("\nSignatures: ").append(std::to_string(report.signed_signature_count)).append(" signed / ")
            .append(std::to_string(report.signature_field_count)).append(" fields; cryptographic validation ")
            .append(report.signature_cryptographic_validation_performed ? "performed" : "not performed");
        summary.append("\nPDF/A conformance: ").append(report.pdfa_conformance_validated ? "validated" : "not validated");
        summary.append("\nCoverage: parsing ").append(report.parsing_completed ? "completed" : "incomplete");
        summary.append(", page tree ").append(report.page_tree_complete ? "complete" : "incomplete");
        summary.append(", image resources ").append(report.image_resource_traversal_complete ? "complete" : "incomplete");
        summary.append("; ").append(std::to_string(report.qpdf_warning_count)).append(" parser warnings");
        if (report.findings_truncated) summary.append("; findings truncated");
        if (report.messages_truncated) summary.append("; some messages truncated");
        summary.append("\nA READY result applies only to completed profile checks. It is not cryptographic signature verification or PDF/A certification.");
        summary_->value(summary.c_str());

        findings_->clear();
        for (const auto& finding : report.findings) {
            std::string row = "[";
            row.append(pdf::to_string(finding.severity)).append("] ");
            if (finding.page_number != 0U) row.append("Page ").append(std::to_string(finding.page_number)).append(" — ");
            row.append(safe_text(pdf::to_string(finding.kind), 90U)).append(": ")
                .append(safe_text(finding.message, 430U));
            // Do not display finding.subject; for metadata checks it can be a field name.
            findings_->add(row.c_str());
        }
        if (report.findings.empty()) findings_->add("No findings were reported by the completed checks.");
        page_index_ = 0U;
        update_findings_page();

        pages_->clear();
        for (const auto& item : report.pages) {
            std::string row = "Page "; row.append(std::to_string(item.page_number));
            row.append(" — ").append(format_number(item.width_points)).append(" × ")
                .append(format_number(item.height_points)).append(" pt, ")
                .append(orientation_text(item.orientation)).append(", rotation ")
                .append(std::to_string(item.rotation_degrees)).append("°");
            pages_->add(row.c_str());
        }
        if (report.pages.empty()) pages_->add("No page geometry was available.");

        images_->clear();
        for (const auto& item : report.images) {
            std::string row = "Page "; row.append(std::to_string(item.page_number));
            row.append(" — image ").append(std::to_string(item.object_number)).append(" ")
                .append(std::to_string(item.pixel_width)).append("×").append(std::to_string(item.pixel_height))
                .append(" px, ").append(pdf::to_string(item.color_space));
            row.append(", DPI ");
            if (item.minimum_effective_dpi_x && item.minimum_effective_dpi_y) {
                row.append(format_number(*item.minimum_effective_dpi_x)).append(" × ")
                    .append(format_number(*item.minimum_effective_dpi_y));
            } else row.append("unavailable");
            row.append(", placement evidence ").append(item.placement_evidence_complete ? "complete" : "incomplete/unavailable");
            images_->add(row.c_str());
        }
        if (report.images.empty()) images_->add("No image resources were reported.");
    }

    void update_findings_page() {
        if (!report_) return;
        const auto& report = *report_;
        const auto start = page_index_ * findings_per_page_;
        const auto end = std::min(report.findings.size(), start + findings_per_page_);
        const auto page_total = report.findings.empty() ? 0U :
            (report.findings.size() + findings_per_page_ - 1U) / findings_per_page_;
        if (report.findings.size() <= findings_per_page_) {
            page_label_->copy_label(report.findings.empty() ? "No findings" :
                (std::to_string(report.findings.size()) + " findings shown").c_str());
            previous_->deactivate();
            next_->deactivate();
            return;
        }
        const auto label = "Findings slice " + std::to_string(page_index_ + 1U) + " of " +
            std::to_string(page_total) + " (" + std::to_string(start + 1U) + "–" +
            std::to_string(end) + " of " + std::to_string(report.findings.size()) + ")";
        page_label_->copy_label(label.c_str());
        if (page_index_ == 0U) previous_->deactivate(); else previous_->activate();
        if (page_index_ + 1U >= page_total) next_->deactivate(); else next_->activate();
        if (start < end) findings_->topline(static_cast<int>(start + 1U));
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_pdf: choose_pdf(); break;
        case Action::analyze: analyze(); break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested. The active qpdf parse may finish before cancellation is observed.");
            }
            break;
        case Action::previous_page:
            if (page_index_ > 0U) --page_index_;
            update_findings_page();
            break;
        case Action::next_page:
            if (report_ && (page_index_ + 1U) * findings_per_page_ < report_->findings.size()) ++page_index_;
            update_findings_page();
            break;
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Button* choose_pdf_{};
    Fl_Button* analyze_{};
    Fl_Button* cancel_{};
    Fl_Box* selected_label_{};
    Fl_Box* status_{};
    Fl_Tabs* workspace_tabs_{};
    Fl_Group* profile_tab_{};
    Fl_Group* report_tab_{};
    Fl_Scroll* profile_scroll_{};

    Fl_Input* profile_id_{};
    Fl_Input* minimum_file_size_{};
    Fl_Input* maximum_file_size_{};
    Fl_Input* minimum_pages_{};
    Fl_Input* maximum_pages_{};
    Fl_Input* min_width_{};
    Fl_Input* max_width_{};
    Fl_Input* min_height_{};
    Fl_Input* max_height_{};
    Fl_Check_Button* portrait_{};
    Fl_Check_Button* landscape_{};
    Fl_Check_Button* square_{};
    Fl_Input* pdf_versions_{};
    Fl_Check_Button* require_fonts_{};
    Fl_Input* minimum_image_dpi_{};
    Fl_Check_Button* require_xmp_{};
    Fl_Input* allowed_color_spaces_{};
    Fl_Multiline_Input* required_properties_{};
    Fl_Choice* signature_policy_{};
    Fl_Input* required_pdfa_{};
    Fl_Multiline_Input* image_placements_{};
    std::vector<Fl_Widget*> profile_controls_;

    Fl_Box* readiness_{};
    Fl_Multiline_Output* summary_{};
    Fl_Tabs* report_tabs_{};
    Fl_Group* findings_tab_{};
    Fl_Group* pages_tab_{};
    Fl_Group* images_tab_{};
    Fl_Browser* findings_{};
    Fl_Browser* pages_{};
    Fl_Browser* images_{};
    Fl_Box* page_label_{};
    Fl_Button* previous_{};
    Fl_Button* next_{};

    std::vector<ActionContext*> contexts_;
    std::filesystem::path selected_path_;
    std::optional<pdf::PdfSubmissionPreflightReport> report_;
    std::size_t page_index_{};
    static constexpr std::size_t findings_per_page_ = 40U;
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
};

PdfSubmissionPreflightWorkspace::PdfSubmissionPreflightWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

PdfSubmissionPreflightWorkspace::~PdfSubmissionPreflightWorkspace() = default;

} // namespace nudglet::desktop
