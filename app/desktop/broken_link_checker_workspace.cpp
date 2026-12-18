// SPDX-License-Identifier: GPL-3.0-only
#include "broken_link_checker_workspace.h"

#include "nudglet/diagnostics/broken_link_checker.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace links = nudglet::diagnostics;
constexpr double kPollSeconds = 0.10;
constexpr std::size_t kPageSize = 40U;
constexpr std::size_t kMaximumDisplayBytes = 1U << 20U;
constexpr std::size_t kMaximumSelectedPathBytes = 4'096U;
constexpr std::size_t kMaximumDisclosedTargets = links::kBrokenLinkCheckerMaximumRemoteUrls;
constexpr std::size_t kMaximumDisclosedTargetBytes = 512U << 10U;
constexpr std::size_t kMaximumDisclosedTargetSourceBytes = 4'096U;
constexpr std::size_t kMaximumDisclosedTargetDisplayBytes = 16'384U;

enum class Action { choose_files, choose_directory, check, cancel, previous, next, selection_changed, urls_changed };
struct ActionContext { void* owner{}; Action action{}; };
struct Completion {
    std::optional<BrokenLinkCheckerWorkspaceReview> review;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t limit = 1'500U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 12U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA9", "\\u2069"},
    }};
    std::string output;
    output.reserve(std::min(input.size(), limit));
    std::size_t offset = 0U;
    for (; offset < input.size() && output.size() < limit;) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                output.append(replacement); offset += sequence.size(); escaped = true; break;
            }
        }
        if (escaped) continue;
        const auto byte = static_cast<unsigned char>(input[offset]);
        if (byte < 0x20U || byte == 0x7fU) output.push_back(' ');
        else if (input[offset] == '@') output.append("\\x40");
        else output.push_back(input[offset]);
        ++offset;
    }
    if (offset < input.size()) output.append("...");
    return output;
}

[[nodiscard]] std::string filename_utf8(const std::filesystem::path& path) {
    const auto value = path.filename().u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] std::string_view basename(std::string_view path) noexcept {
    const auto separator = path.find_last_of("/\\");
    return separator == std::string_view::npos ? path : path.substr(separator + 1U);
}

[[nodiscard]] bool is_http_target(std::string_view target) noexcept {
    while (!target.empty() && static_cast<unsigned char>(target.front()) <= 0x20U) {
        target.remove_prefix(1U);
    }
    const auto has_prefix = [target](std::string_view prefix) {
        if (target.size() < prefix.size()) return false;
        for (std::size_t index = 0U; index < prefix.size(); ++index) {
            char value = target[index];
            if (value >= 'A' && value <= 'Z') value = static_cast<char>(value - 'A' + 'a');
            if (value != prefix[index]) return false;
        }
        return true;
    };
    return has_prefix("http://") || has_prefix("https://");
}

[[nodiscard]] std::vector<std::string> parse_urls(std::string_view input, std::string& error) {
    std::vector<std::string> urls;
    std::size_t start = 0U;
    while (start < input.size()) {
        const auto newline = input.find('\n', start);
        const auto end = newline == std::string_view::npos ? input.size() : newline;
        auto line = input.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);
        if (!line.empty()) {
            if (urls.size() == links::kBrokenLinkCheckerMaximumRemoteUrls) {
                error = "At most 1,000 additional URLs may be selected.";
                return {};
            }
            urls.emplace_back(line);
        }
        if (newline == std::string_view::npos) break;
        start = newline + 1U;
    }
    return urls;
}

[[nodiscard]] std::string hide_query_values(std::string_view url,
                                            std::size_t display_limit = 1'500U) {
    const auto fragment = url.find('#');
    const auto visible_end = fragment == std::string_view::npos ? url.size() : fragment;
    const auto found_query = url.find('?');
    const auto query = found_query != std::string_view::npos && found_query < visible_end
        ? found_query : std::string_view::npos;
    const auto base_end = query == std::string_view::npos ? visible_end : query;
    const auto base = url.substr(0U, base_end);
    std::string output;
    const auto scheme = base.find("://");
    if (scheme != std::string_view::npos) {
        const auto authority_start = scheme + 3U;
        const auto authority_end = base.find_first_of("/", authority_start);
        const auto end = authority_end == std::string_view::npos ? base.size() : authority_end;
        const auto at = base.rfind('@', end);
        if (at != std::string_view::npos && at >= authority_start) {
            output.append(base.substr(0U, authority_start)).append("[REDACTED]@").append(base.substr(at + 1U));
        } else {
            output.assign(base);
        }
    } else {
        output.assign(base);
    }
    if (query != std::string_view::npos) {
        output.push_back('?');
        std::size_t start = query + 1U;
        while (start <= visible_end) {
            const auto separator = url.find('&', start);
            const auto end = separator == std::string_view::npos || separator >= visible_end ? visible_end : separator;
            const auto parameter = url.substr(start, end - start);
            if (start > query + 1U) output.push_back('&');
            const auto equals = parameter.find('=');
            if (equals == std::string_view::npos) output.append(parameter);
            else output.append(parameter.substr(0U, equals)).append("=[REDACTED]");
            if (end == visible_end) break;
            start = end + 1U;
        }
    }
    if (fragment != std::string_view::npos) output.append("#[FRAGMENT OMITTED]");
    return safe_display(output, display_limit);
}

[[nodiscard]] std::string finding_url(const links::BrokenLinkFinding& finding) {
    return hide_query_values(finding.target);
}

[[nodiscard]] BrokenLinkCheckerConsentDisclosure build_disclosure(
    const links::BrokenLinkCheckerReport& report) {
    BrokenLinkCheckerConsentDisclosure disclosure;
    std::set<std::string_view, std::less<>> targets;
    for (const auto& finding : report.findings) {
        if (finding.status == links::BrokenLinkStatus::network_not_authorized && is_http_target(finding.target)) {
            targets.emplace(finding.target);
        }
    }

    disclosure.unique_target_count = targets.size();
    disclosure.complete = !report.files_truncated && !report.links_truncated && !report.findings_truncated &&
                          targets.size() <= kMaximumDisclosedTargets;
    std::size_t total_bytes = 0U;
    for (const auto target : targets) {
        if (disclosure.public_targets.size() >= kMaximumDisclosedTargets ||
            target.size() > kMaximumDisclosedTargetSourceBytes) {
            disclosure.complete = false;
            break;
        }
        auto safe_target = hide_query_values(target, kMaximumDisclosedTargetDisplayBytes);
        if (safe_target.size() + 1U > kMaximumDisclosedTargetBytes - total_bytes) {
            disclosure.complete = false;
            break;
        }
        total_bytes += safe_target.size() + 1U;
        disclosure.public_targets.push_back(std::move(safe_target));
    }
    if (disclosure.public_targets.size() != disclosure.unique_target_count) {
        disclosure.complete = false;
    }
    return disclosure;
}

} // namespace

BrokenLinkCheckerWorkspaceSession::BrokenLinkCheckerWorkspaceSession(
    BrokenLinkCheckerWorkspaceScanner scanner)
    : scanner_(scanner ? std::move(scanner)
                       : [](const links::BrokenLinkCheckerInput& input,
                            const links::BrokenLinkCheckerOptions& options, std::stop_token cancellation) {
                             return links::check_broken_links(input, options, cancellation);
                         }) {}

OperationResult<BrokenLinkCheckerWorkspaceReview>
BrokenLinkCheckerWorkspaceSession::inspect_offline(const links::BrokenLinkCheckerInput& input,
                                                    std::stop_token cancellation) {
    invalidate();
    links::BrokenLinkCheckerOptions options;
    options.user_confirmed_network_access = false;
    auto result = scanner_(input, options, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
        return *error;
    }

    BrokenLinkCheckerWorkspaceReview review;
    review.report = std::get<links::BrokenLinkCheckerReport>(std::move(result));
    review.disclosure = build_disclosure(review.report);
    if (review.disclosure.complete && review.disclosure.unique_target_count > 0U) {
        pending_paths_ = input.selected_paths;
        pending_urls_ = input.supplied_urls;
        authorization_pending_ = true;
        review.network_authorization_pending = true;
    }
    return review;
}

OperationResult<BrokenLinkCheckerWorkspaceReview>
BrokenLinkCheckerWorkspaceSession::authorize_disclosed_targets(std::stop_token cancellation) {
    if (!authorization_pending_) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "A complete offline destination review is required before network access."};
    }

    links::BrokenLinkCheckerInput input{std::move(pending_paths_), std::move(pending_urls_)};
    invalidate(); // The authorization applies to exactly one attempt, including failures and cancellation.
    links::BrokenLinkCheckerOptions options;
    options.user_confirmed_network_access = true;
    auto result = scanner_(input, options, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
        return *error;
    }

    BrokenLinkCheckerWorkspaceReview review;
    review.report = std::get<links::BrokenLinkCheckerReport>(std::move(result));
    review.network_authorization_used = true;
    return review;
}

void BrokenLinkCheckerWorkspaceSession::invalidate() noexcept {
    pending_paths_.clear();
    pending_urls_.clear();
    authorization_pending_ = false;
}

bool BrokenLinkCheckerWorkspaceSession::authorization_pending() const noexcept {
    return authorization_pending_;
}

std::string format_broken_link_finding_line(const links::BrokenLinkFinding& finding) {
    const std::string source_name = finding.source_path.empty() ? "Supplied URL" :
        safe_display(basename(finding.source_path), 160U);
    std::string line = "[";
    line.append(links::to_string(finding.status)).append("] ").append(source_name);
    if (finding.line > 0U) line.append(":").append(std::to_string(finding.line));
    line.append("  —  ").append(finding_url(finding));
    return line;
}

std::string format_broken_link_finding_detail(const links::BrokenLinkFinding& finding) {
    std::string text = "Status: ";
    text.append(links::to_string(finding.status));
    text.append("\nSource: ").append(finding.source_path.empty() ? "Supplied URL" :
        safe_display(basename(finding.source_path), 500U));
    if (finding.line > 0U) text.append("\nLine: ").append(std::to_string(finding.line));
    text.append("\nTarget: ").append(finding_url(finding));
    if (!finding.final_url.empty()) text.append("\nFinal URL: ").append(hide_query_values(finding.final_url));
    if (finding.http_status > 0) text.append("\nHTTP status: ").append(std::to_string(finding.http_status));
    if (finding.redirect_count > 0U) text.append("\nRedirect hops: ").append(std::to_string(finding.redirect_count));
    text.append("\nDetails: ").append(safe_display(finding.explanation, 2'000U));
    return text;
}

std::string format_broken_link_checker_workspace_summary(const BrokenLinkCheckerWorkspaceReview& review) {
    const auto& report = review.report;
    std::string text = "Files scanned: " + std::to_string(report.files_scanned);
    text.append("  |  Links found: ").append(std::to_string(report.links_found));
    text.append("  |  Public URLs checked: ").append(std::to_string(report.unique_remote_urls_checked));
    text.append("  |  Findings: ").append(std::to_string(report.findings.size()));
    text.append("\nCoverage: ").append(report.files_truncated || report.links_truncated || report.findings_truncated
        ? "incomplete — a configured limit was reached" : "within configured scan limits");
    if (review.disclosure.unique_target_count > 0U) {
        text.append("\n\nHTTP(S) destinations found during the offline review: ")
            .append(std::to_string(review.disclosure.unique_target_count));
        text.append("\nCredentials, query values, and fragments are hidden. Query values may be sent; only public addresses are contacted, and redirects may reach additional public hosts.");
        for (const auto& target : review.disclosure.public_targets) {
            if (text.size() + target.size() + 4U > kMaximumDisplayBytes) break;
            text.append("\n- ").append(target);
        }
        if (!review.disclosure.complete) {
            text.append("\nThe complete destination set cannot be shown within workspace limits; network checking is disabled for this review.");
        } else if (review.network_authorization_pending) {
            text.append("\nCheck the per-run authorization box, then choose Check disclosed URLs to contact these destinations.");
        }
    }
    for (const auto& limitation : report.limitations) {
        if (text.size() >= kMaximumDisplayBytes) break;
        const auto safe_limitation = safe_display(limitation, 500U);
        if (text.size() + safe_limitation.size() + 3U > kMaximumDisplayBytes) break;
        text.append("\n- ").append(safe_limitation);
    }
    if (text.size() > kMaximumDisplayBytes) text.resize(kMaximumDisplayBytes);
    return text;
}

std::string broken_link_checker_workspace_error(const nudglet::OperationError& error) {
    if (error.code == nudglet::OperationErrorCode::cancelled) {
        return "Link checking was cancelled; partial results and pending authorization were discarded.";
    }
    return "Link checking failed. Partial results and pending authorization were discarded; source paths and URLs are hidden.";
}

class BrokenLinkCheckerWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }
    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) { worker_.request_stop(); worker_.join(); }
        if (page_ != nullptr) {
            if (page_->parent() != nullptr) page_->parent()->remove(page_);
            delete page_;
        }
    }

private:
    static void callback(Fl_Widget*, void* raw) {
        auto* context = static_cast<ActionContext*>(raw);
        static_cast<Impl*>(context->owner)->perform(context->action);
    }
    static void poll_callback(void* raw) { static_cast<Impl*>(raw)->poll(); }

    void build_ui() {
        const int x = parent_->x(), y = parent_->y(), width = parent_->w(), height = parent_->h();
        const int left = x + 14, full = std::max(140, width - 28);
        parent_->begin(); page_ = new Fl_Group(x, y, width, height, "Broken Link Checker"); page_->begin();
        auto* title = new Fl_Box(left, y + 8, full, 28, "Broken Link Checker");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); title->labelfont(FL_BOLD); title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 42,
            "Check explicitly selected Markdown/HTML files, local project folders, and optional HTTP(S) links. Local targets stay offline; public URL checks require your explicit consent.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); intro->labelsize(12);
        choose_files_ = add_button(left, y + 84, 146, "Choose documents…", Action::choose_files);
        choose_directory_ = add_button(left + 154, y + 84, 146, "Choose project folder…", Action::choose_directory);
        check_ = add_button(left + 312, y + 84, 146, "Review locally", Action::check, true);
        cancel_ = add_button(left + 446, y + 84, 90, "Cancel", Action::cancel); cancel_->deactivate();
        sources_ = new Fl_Browser(left, y + 120, full, 48); sources_->type(FL_HOLD_BROWSER); sources_->textsize(11);
        auto* urls_label = new Fl_Box(left, y + 174, full, 20,
            "Optional additional HTTP(S) URLs — one per line; query values are omitted from review output");
        urls_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); urls_label->labelsize(11);
        urls_ = new Fl_Multiline_Input(left, y + 196, full, 52);
        urls_->maximum_size(static_cast<int>(links::kBrokenLinkCheckerMaximumSuppliedUrlBytes));
        auto urls_context = std::make_unique<ActionContext>(ActionContext{this, Action::urls_changed});
        urls_->callback(callback, urls_context.get()); contexts_.push_back(std::move(urls_context));
        network_consent_ = new Fl_Check_Button(left, y + 252, full, 28,
            "I authorize this run to request disclosed HTTP(S) targets and follow public redirects (public addresses only)");
        network_consent_->value(0);
        network_consent_->deactivate();
        status_ = new Fl_Box(left, y + 282, full, 32, "Select documents or a folder to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_ = new Fl_Multiline_Input(left, y + 318, full, 72, "Summary and coverage");
        summary_->align(FL_ALIGN_TOP_LEFT); summary_->readonly(1);
        findings_ = new Fl_Browser(left, y + 404, full, std::max(80, height - 506)); findings_->type(FL_HOLD_BROWSER); findings_->textsize(11);
        auto selection_context = std::make_unique<ActionContext>(ActionContext{this, Action::selection_changed});
        findings_->callback(callback, selection_context.get()); contexts_.push_back(std::move(selection_context));
        previous_ = add_button(left, y + height - 94, 100, "Previous", Action::previous);
        page_label_ = new Fl_Box(left + 108, y + height - 94, 190, 26, "No findings loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_ = add_button(left + 306, y + height - 94, 100, "Next", Action::next);
        detail_ = new Fl_Multiline_Input(left + 416, y + height - 126, std::max(180, full - 416), 58, "Selected finding");
        detail_->align(FL_ALIGN_TOP_LEFT); detail_->readonly(1);
        page_->end(); parent_->end();
        previous_->deactivate(); next_->deactivate();
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 28, label); button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        button->callback(callback, context.get()); contexts_.push_back(std::move(context));
        return button;
    }

    void set_status(std::string_view text) {
        const auto label = "Status: " + safe_display(text, 300U); status_->copy_label(label.c_str());
    }

    void add_paths(std::vector<std::filesystem::path> incoming) {
        for (auto& path : incoming) {
            if (std::find(paths_.begin(), paths_.end(), path) == paths_.end()) paths_.push_back(std::move(path));
            if (paths_.size() > links::kBrokenLinkCheckerMaximumSelectedPaths) {
                paths_.pop_back(); set_status("The selection exceeds 256 paths."); break;
            }
        }
        sources_->clear();
        for (std::size_t index = 0U; index < paths_.size(); ++index) {
            const auto line = "Selected " + std::to_string(index + 1U) + ": " + safe_display(filename_utf8(paths_[index]), 240U);
            sources_->add(line.c_str());
        }
        session_.invalidate(); clear_report(); network_consent_->value(0); update_network_controls();
        set_status("Selected sources are read locally. Directories are traversed without following symbolic links.");
    }

    void choose_files() {
        Fl_Native_File_Chooser chooser; chooser.title("Select local Markdown or HTML files");
        chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE); chooser.options(0);
        chooser.filter("Documents	*.{md,markdown,html,htm}\nAll files	*");
        const int result = chooser.show();
        if (result != 0) { if (result < 0) set_status("The document picker could not open."); return; }
        std::vector<std::filesystem::path> incoming;
        const auto count = static_cast<std::size_t>(std::max(0, chooser.count()));
        if (count > links::kBrokenLinkCheckerMaximumSelectedPaths) { set_status("Select at most 256 paths in total."); return; }
        for (std::size_t index = 0U; index < count; ++index) {
            const char* raw = chooser.filename(static_cast<int>(index));
            if (raw == nullptr) continue;
            if (std::char_traits<char>::length(raw) > kMaximumSelectedPathBytes) { set_status("A selected path exceeds the 4 KiB path limit."); return; }
            try { incoming.push_back(std::filesystem::u8path(raw)); }
            catch (const std::exception&) { set_status("A selected path is not valid UTF-8."); return; }
        }
        add_paths(std::move(incoming));
    }

    void choose_directory() {
        Fl_Native_File_Chooser chooser; chooser.title("Select a local project folder");
        chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY); chooser.options(0);
        const int result = chooser.show();
        if (result != 0) { if (result < 0) set_status("The folder picker could not open."); return; }
        const char* raw = chooser.filename();
        if (raw == nullptr) return;
        if (std::char_traits<char>::length(raw) > kMaximumSelectedPathBytes) { set_status("The selected path exceeds the 4 KiB path limit."); return; }
        try { add_paths({std::filesystem::u8path(raw)}); }
        catch (const std::exception&) { set_status("The selected path is not valid UTF-8."); }
    }

    void start_check() {
        if (busy_) return;
        const bool authorize = session_.authorization_pending();
        links::BrokenLinkCheckerInput input;
        if (authorize) {
            if (network_consent_->value() == 0) {
                set_status("Review the disclosed destinations and check the per-run authorization box before contacting them.");
                return;
            }
            network_consent_->value(0);
        } else {
            std::string error;
            auto supplied = parse_urls(urls_->value() == nullptr ? "" : urls_->value(), error);
            if (!error.empty()) { set_status(error); return; }
            if (paths_.empty() && supplied.empty()) { set_status("Select local documents or enter one or more URLs."); return; }
            input = links::BrokenLinkCheckerInput{paths_, std::move(supplied)};
        }
        clear_report();
        busy_ = true; set_controls(false);
        set_status(authorize
            ? "Checking the disclosed destinations. Query values may be sent, and public redirects may contact additional hosts…"
            : "Reviewing selected content locally. No public HTTP request will be sent during this step…");
        if (worker_.joinable()) worker_.join();
        { std::lock_guard lock(mutex_); completion_.reset(); }
        worker_ = std::jthread([this, input = std::move(input), authorize](std::stop_token token) mutable {
            Completion completion;
            try {
                auto result = authorize ? session_.authorize_disclosed_targets(token)
                                        : session_.inspect_offline(input, token);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&result)) completion.error = *failure;
                else completion.review = std::get<BrokenLinkCheckerWorkspaceReview>(std::move(result));
            } catch (const std::exception&) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "Link checking failed."};
            } catch (...) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "Link checking failed with an unknown error."};
            }
            { std::lock_guard lock(mutex_); completion_ = std::move(completion); }
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void set_controls(bool enabled) {
        for (auto* widget : {static_cast<Fl_Widget*>(choose_files_), static_cast<Fl_Widget*>(choose_directory_),
                             static_cast<Fl_Widget*>(check_), static_cast<Fl_Widget*>(urls_),
                             static_cast<Fl_Widget*>(network_consent_)}) {
            if (enabled) widget->activate(); else widget->deactivate();
        }
        if (enabled) cancel_->deactivate(); else cancel_->activate();
        if (enabled) update_network_controls();
    }

    void update_network_controls() {
        if (session_.authorization_pending()) {
            check_->copy_label("Check disclosed URLs");
            network_consent_->activate();
        } else {
            check_->copy_label("Review locally");
            network_consent_->value(0);
            network_consent_->deactivate();
        }
    }

    void poll() {
        std::optional<Completion> completion;
        { std::lock_guard lock(mutex_); if (completion_) { completion = std::move(completion_); completion_.reset(); } }
        if (!completion) { Fl::repeat_timeout(kPollSeconds, poll_callback, this); return; }
        if (worker_.joinable()) worker_.join();
        busy_ = false; set_controls(true);
        if (completion->error) {
            session_.invalidate(); clear_report(); update_network_controls();
            set_status(broken_link_checker_workspace_error(*completion->error)); return;
        }
        if (!completion->review) return;
        review_ = std::move(completion->review); page_index_ = 0U;
        render_summary(); render_page();
        update_network_controls();
        if (review_->network_authorization_pending) {
            set_status("Offline review complete. Inspect every disclosed destination in the summary before authorizing this run.");
        } else if (review_->network_authorization_used) {
            set_status("Review complete. The per-run authorized network scan finished; blocked and failed destinations are shown in the findings.");
        } else if (!review_->disclosure.complete && review_->disclosure.unique_target_count > 0U) {
            set_status("Offline review complete, but the full destination set does not fit the disclosure limits; network checking is disabled.");
        } else {
            set_status("Review complete. No public HTTP request was sent; local checks and coverage limits are shown in the report.");
        }
    }

    void render_summary() {
        if (!review_) { summary_->value(""); return; }
        const auto text = format_broken_link_checker_workspace_summary(*review_);
        summary_->value(text.c_str());
    }

    void render_page() {
        findings_->clear(); detail_->value("");
        const auto count = review_ ? review_->report.findings.size() : 0U;
        const auto pages = count == 0U ? 0U : (count + kPageSize - 1U) / kPageSize;
        const auto start = page_index_ * kPageSize;
        const auto end = std::min(count, start + kPageSize);
        if (review_) {
            for (std::size_t index = start; index < end; ++index) {
                const auto line = format_broken_link_finding_line(review_->report.findings[index]);
                findings_->add(line.c_str());
            }
        }
        const auto label = pages == 0U ? "No findings reported" :
            "Page " + std::to_string(page_index_ + 1U) + " of " + std::to_string(pages) +
            "  —  " + std::to_string(count) + " findings";
        page_label_->copy_label(label.c_str());
        if (pages == 0U || page_index_ == 0U) previous_->deactivate(); else previous_->activate();
        if (pages == 0U || page_index_ + 1U >= pages) next_->deactivate(); else next_->activate();
    }

    void show_selected_detail() {
        if (!review_ || findings_->value() <= 0) { detail_->value(""); return; }
        const auto index = page_index_ * kPageSize + static_cast<std::size_t>(findings_->value() - 1);
        if (index >= review_->report.findings.size()) return;
        const auto text = format_broken_link_finding_detail(review_->report.findings[index]);
        detail_->value(text.c_str());
    }

    void clear_report() {
        review_.reset(); findings_->clear(); summary_->value(""); detail_->value(""); page_index_ = 0U;
        page_label_->copy_label("No findings loaded"); previous_->deactivate(); next_->deactivate();
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_files: choose_files(); break;
        case Action::choose_directory: choose_directory(); break;
        case Action::check: start_check(); break;
        case Action::cancel:
            if (worker_.joinable()) { worker_.request_stop(); set_status("Cancellation requested; partial results and pending authorization will be discarded."); }
            break;
        case Action::previous: if (page_index_ > 0U) --page_index_; render_page(); break;
        case Action::next:
            if (review_ && (page_index_ + 1U) * kPageSize < review_->report.findings.size()) ++page_index_;
            render_page(); break;
        case Action::selection_changed: show_selected_detail(); break;
        case Action::urls_changed:
            session_.invalidate(); network_consent_->value(0); clear_report(); update_network_controls();
            set_status("URL input changed. Run a new offline review before any public URL check.");
            break;
        }
    }

    Fl_Tabs* parent_{}; Fl_Group* page_{}; Fl_Browser* sources_{}; Fl_Multiline_Input* urls_{};
    Fl_Check_Button* network_consent_{}; Fl_Multiline_Input* summary_{}; Fl_Browser* findings_{};
    Fl_Multiline_Input* detail_{}; Fl_Box* status_{}; Fl_Box* page_label_{};
    Fl_Button* choose_files_{}; Fl_Button* choose_directory_{}; Fl_Button* check_{}; Fl_Button* cancel_{};
    Fl_Button* previous_{}; Fl_Button* next_{}; std::vector<std::unique_ptr<ActionContext>> contexts_;
    std::vector<std::filesystem::path> paths_; std::optional<BrokenLinkCheckerWorkspaceReview> review_;
    BrokenLinkCheckerWorkspaceSession session_;
    std::jthread worker_; std::mutex mutex_; std::optional<Completion> completion_; std::size_t page_index_{};
    bool busy_{};
};

BrokenLinkCheckerWorkspace::BrokenLinkCheckerWorkspace(Fl_Tabs& parent)
    : impl_(std::make_unique<Impl>(parent)) {}
BrokenLinkCheckerWorkspace::~BrokenLinkCheckerWorkspace() = default;

} // namespace nudglet::desktop
