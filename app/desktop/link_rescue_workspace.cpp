// SPDX-License-Identifier: GPL-3.0-only
#include "link_rescue_workspace.h"
#include "link_rescue_workspace_policy.h"

#include "nudglet/diagnostics/link_rescue.h"
#include "nudglet/diagnostics/public_http_hop.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace links = nudglet::diagnostics;
constexpr double kPollSeconds = 0.10;
constexpr std::size_t kPageSize = 40U;
constexpr std::size_t kMaximumDisplayBytes = 1U << 20U;
constexpr std::size_t kMaximumClipboardBytes =
    links::kLinkRescueMaximumBatchTargets * (links::kLinkRescueMaximumUrlBytes + 1U);
constexpr std::size_t kMaximumResolutionTextBytes = 64U * 1'024U;
constexpr std::size_t kMaximumSanitizedUrlBytes = 40'000U;

enum class Mode : int { clean_urls = 0, canonical_html = 1, decode_component = 2, resolve_urls = 3 };
enum class Action {
    mode_changed,
    input_changed,
    options_changed,
    consent_changed,
    run_local,
    prepare_resolution,
    resolve_reviewed,
    cancel,
    copy,
    previous,
    next,
    view_changed,
    result_selected,
};

struct ActionContext { void* owner{}; Action action{}; };

struct Completion {
    std::optional<std::vector<links::LinkRescueResult>> cleaned;
    std::optional<links::CanonicalLinkExtraction> canonical;
    std::optional<std::string> decoded_component;
    std::optional<std::vector<links::LinkRescueResolvedUrl>> resolved;
    std::optional<nudglet::OperationError> error;
};

struct DuplicateReference { std::size_t result_index{}; std::size_t duplicate_index{}; };

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t limit = kMaximumSanitizedUrlBytes) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 23U> hidden{{
        {"\xD8\x9C", "\\u061C"}, {"\xE2\x80\x8B", "\\u200B"},
        {"\xE2\x80\x8C", "\\u200C"}, {"\xE2\x80\x8D", "\\u200D"},
        {"\xE2\x80\x8E", "\\u200E"}, {"\xE2\x80\x8F", "\\u200F"},
        {"\xE2\x80\xAA", "\\u202A"}, {"\xE2\x80\xAB", "\\u202B"},
        {"\xE2\x80\xAC", "\\u202C"}, {"\xE2\x80\xAD", "\\u202D"},
        {"\xE2\x80\xAE", "\\u202E"}, {"\xE2\x80\xA8", "\\u2028"},
        {"\xE2\x80\xA9", "\\u2029"}, {"\xE2\x81\xA6", "\\u2066"},
        {"\xE2\x81\xA7", "\\u2067"}, {"\xE2\x81\xA8", "\\u2068"},
        {"\xE2\x81\xA9", "\\u2069"}, {"\xE2\x81\xAA", "\\u206A"},
        {"\xE2\x81\xAB", "\\u206B"}, {"\xE2\x81\xAC", "\\u206C"},
        {"\xE2\x81\xAD", "\\u206D"}, {"\xE2\x81\xAE", "\\u206E"},
        {"\xE2\x81\xAF", "\\u206F"},
    }};
    std::string output;
    output.reserve(std::min(input.size(), limit));
    std::size_t offset = 0U;
    while (offset < input.size() && output.size() < limit) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                output.append(replacement);
                offset += sequence.size();
                escaped = true;
                break;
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

[[nodiscard]] std::vector<std::string> parse_lines(std::string_view input, std::size_t maximum_count,
                                                   std::size_t maximum_bytes, std::string& error) {
    if (input.size() > maximum_bytes) {
        error = "The pasted input exceeds the supported size limit.";
        return {};
    }
    std::vector<std::string> lines;
    std::size_t start = 0U;
    while (start < input.size()) {
        const auto newline = input.find('\n', start);
        const auto end = newline == std::string_view::npos ? input.size() : newline;
        auto line = input.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);
        if (!line.empty()) {
            if (lines.size() == maximum_count) {
                error = "The input contains more entries than this operation allows.";
                return {};
            }
            lines.emplace_back(line);
        }
        if (newline == std::string_view::npos) break;
        start = newline + 1U;
    }
    return lines;
}

} // namespace

class LinkRescueWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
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
        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Link Rescue");
        page_->begin();

        auto* title = new Fl_Box(left, y + 8, full, 28, "Link Rescue");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); title->labelfont(FL_BOLD); title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 42,
            "Clean and inspect links locally. Public short-link resolution is a separate, review-first action that requires explicit consent.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); intro->labelsize(12);

        mode_ = new Fl_Choice(left + 90, y + 82, 250, 26, "Operation");
        mode_->align(FL_ALIGN_LEFT);
        mode_->add("Clean URL batch");
        mode_->add("Extract canonical URL from HTML");
        mode_->add("Decode one URL component");
        mode_->add("Resolve reviewed short links");
        mode_->value(0);
        add_callback(*mode_, Action::mode_changed);

        source_label_ = new Fl_Box(left, y + 115, full, 20, "HTTP(S) URLs, one per line");
        source_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); source_label_->labelsize(11);
        source_ = new Fl_Multiline_Input(left, y + 136, full, 112);
        source_->maximum_size(static_cast<int>(links::kLinkRescueMaximumBatchBytes));
        source_->when(FL_WHEN_CHANGED);
        add_callback(*source_, Action::input_changed);

        remove_tracking_ = new Fl_Check_Button(left, y + 253, 240, 24,
            "Remove known tracking parameters");
        remove_tracking_->value(1);
        add_callback(*remove_tracking_, Action::options_changed);
        detect_duplicates_ = new Fl_Check_Button(left + 254, y + 253, 260, 24,
            "Report repeated query parameter names");
        detect_duplicates_->value(1);
        add_callback(*detect_duplicates_, Action::options_changed);

        primary_ = add_button(left, y + 283, 196, "Clean links locally", Action::run_local, true);
        cancel_ = add_button(left + 206, y + 283, 92, "Cancel", Action::cancel);
        cancel_->deactivate();
        copy_ = add_button(left + 308, y + 283, 116, "Copy output", Action::copy);
        copy_->deactivate();

        review_label_ = new Fl_Box(left, y + 316, full, 34,
            "Resolution review: prepared URLs below are the exact destinations submitted if you authorize requests. Query values may contain private data.");
        review_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); review_label_->labelsize(11);
        review_ = new Fl_Multiline_Input(left, y + 350, full, 66);
        review_->readonly(1);
        disclosure_ = new Fl_Box(left, y + 420, full, 47,
            kLinkRescueNetworkDisclosure.data());
        disclosure_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); disclosure_->labelsize(10);
        consent_ = new Fl_Check_Button(left, y + 467, full, 26,
            "I reviewed the prepared destinations and authorize these public HTTP(S) requests");
        consent_->value(0); consent_->deactivate(); add_callback(*consent_, Action::consent_changed);
        resolve_ = add_button(left + full - 208, y + 496, 208, "Resolve reviewed URLs", Action::resolve_reviewed, true);
        resolve_->deactivate();

        status_ = new Fl_Box(left, y + 497, std::max(100, full - 220), 32, "Select an operation to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); status_->labelsize(11);
        summary_ = new Fl_Multiline_Input(left, y + 532, full, 50, "Summary");
        summary_->align(FL_ALIGN_TOP_LEFT); summary_->readonly(1);
        view_ = new Fl_Choice(left + 56, y + 587, 205, 24, "Show");
        view_->align(FL_ALIGN_LEFT); view_->add("Results"); view_->add("Duplicate parameters"); view_->value(0);
        add_callback(*view_, Action::view_changed);
        rows_ = new Fl_Browser(left, y + 615, full, std::max(70, height - 690));
        rows_->textsize(11);
        add_callback(*rows_, Action::result_selected);
        previous_ = add_button(left, y + height - 62, 92, "Previous", Action::previous);
        page_label_ = new Fl_Box(left + 100, y + height - 62, 200, 26, "No report loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_ = add_button(left + 308, y + height - 62, 92, "Next", Action::next);

        page_->end();
        parent_->end();
        previous_->deactivate();
        next_->deactivate();
        update_mode();
    }

    void add_callback(Fl_Widget& widget, Action action) {
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        widget.callback(callback, context.get());
        contexts_.push_back(std::move(context));
    }

    static void set_widget_visible(Fl_Widget* widget, bool visible) {
        if (visible) widget->show();
        else widget->hide();
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 28, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        add_callback(*button, action);
        return button;
    }

    [[nodiscard]] Mode current_mode() const noexcept { return static_cast<Mode>(mode_->value()); }

    void set_status(std::string_view text) {
        const auto shown = "Status: " + safe_display(text, 400U);
        status_->copy_label(shown.c_str());
    }

    void update_mode() {
        const auto mode = current_mode();
        const char* label = "HTTP(S) URLs, one per line";
        const char* hint = "Paste absolute HTTP(S) URLs, one per line. At most 1,000 URLs and 1 MiB total are accepted; each URL is limited to 8 KiB.";
        const char* action_label = "Clean links locally";
        if (mode == Mode::canonical_html) {
            label = "HTML source (paste up to 1 MiB; extraction is offline)";
            hint = "Paste HTML source containing <link rel=\"canonical\" href=\"…\"> elements. This workspace does not fetch a page.";
            action_label = "Extract canonical URL";
        } else if (mode == Mode::decode_component) {
            label = "One encoded URL component (not a complete URL)";
            hint = "Paste one path segment, query key/value, or fragment component (maximum 8 KiB). Reserved delimiters remain data.";
            action_label = "Decode component locally";
        } else if (mode == Mode::resolve_urls) {
            label = "HTTP(S) URLs to prepare for resolution, one per line";
            hint = "Prepare up to 20 URLs (64 KiB total, 8 KiB each) and deduplicate offline. Nothing is sent until you review them, check consent, and choose Resolve.";
            action_label = "Prepare destinations offline";
        }
        source_label_->copy_label(label);
        primary_->copy_label(action_label);
        const bool url_settings = mode != Mode::decode_component;
        const bool resolution = mode == Mode::resolve_urls;
        set_widget_visible(remove_tracking_, url_settings);
        set_widget_visible(detect_duplicates_, mode == Mode::clean_urls);
        set_widget_visible(review_label_, resolution);
        set_widget_visible(review_, resolution);
        set_widget_visible(disclosure_, resolution);
        set_widget_visible(consent_, resolution);
        set_widget_visible(resolve_, resolution);
        const int left = parent_->x() + 14;
        const int full = std::max(140, parent_->w() - 28);
        const int y = parent_->y();
        const int height = parent_->h();
        if (resolution) {
            status_->resize(left, y + 497, std::max(100, full - 220), 32);
            summary_->resize(left, y + 532, full, 50);
            view_->resize(left + 56, y + 587, 205, 24);
            rows_->resize(left, y + 615, full, std::max(70, height - 690));
        } else {
            status_->resize(left, y + 316, full, 32);
            summary_->resize(left, y + 351, full, 60);
            view_->resize(left + 56, y + 418, 205, 24);
            rows_->resize(left, y + 447, full, std::max(70, height - 522));
        }
        const auto label_text = "Status: " + std::string(hint);
        status_->copy_label(safe_display(label_text, 420U).c_str());
        view_->value(0);
        refresh_rows();
    }

    void clear_report() {
        report_.reset();
        rows_->clear();
        summary_->value("");
        copy_text_.clear();
        copy_->deactivate();
        page_index_ = 0U;
        view_->value(0);
        page_label_->copy_label("No report loaded");
        previous_->deactivate();
        next_->deactivate();
    }

    void invalidate_prepared_resolution() {
        resolution_review_.invalidate();
        prepared_duplicate_count_ = 0U;
        review_->value("");
        consent_->value(0);
        consent_->deactivate();
        resolve_->deactivate();
    }

    [[nodiscard]] links::LinkRescueOptions link_options() const noexcept {
        return links::LinkRescueOptions{.remove_tracking_parameters = remove_tracking_->value() != 0,
                                        .detect_duplicate_parameters = detect_duplicates_->value() != 0};
    }

    void input_changed() {
        clear_report();
        invalidate_prepared_resolution();
        set_status("Input changed. Any prior review or network consent has been cleared.");
    }

    void options_changed() {
        clear_report();
        invalidate_prepared_resolution();
        set_status("Cleanup options changed. Prepare the report again; prior resolution consent was cleared.");
    }

    void mode_changed() {
        clear_report();
        invalidate_prepared_resolution();
        update_mode();
    }

    void run_local() {
        if (busy_) return;
        const auto mode = current_mode();
        if (mode == Mode::resolve_urls) {
            prepare_resolution();
            return;
        }
        clear_report();
        const std::string input = source_->value() == nullptr ? "" : source_->value();
        auto options = link_options();
        if (mode == Mode::clean_urls) {
            std::string parse_error;
            auto urls = parse_lines(input, links::kLinkRescueMaximumBatchTargets,
                                    links::kLinkRescueMaximumBatchBytes, parse_error);
            if (!parse_error.empty()) { set_status(parse_error); return; }
            if (urls.empty()) { set_status("Paste at least one HTTP(S) URL."); return; }
            start_worker([urls = std::move(urls), options](std::stop_token token) mutable {
                Completion result;
                auto operation = links::clean_link_urls(urls, options, token);
                if (const auto* error = std::get_if<nudglet::OperationError>(&operation)) result.error = *error;
                else result.cleaned = std::get<std::vector<links::LinkRescueResult>>(std::move(operation));
                return result;
            }, "Cleaning URLs locally…");
        } else if (mode == Mode::canonical_html) {
            if (input.empty()) { set_status("Paste HTML source to inspect."); return; }
            options.detect_duplicate_parameters = false;
            start_worker([input, options](std::stop_token token) {
                Completion result;
                auto operation = links::extract_canonical_url(input, options, token);
                if (const auto* error = std::get_if<nudglet::OperationError>(&operation)) result.error = *error;
                else result.canonical = std::get<links::CanonicalLinkExtraction>(std::move(operation));
                return result;
            }, "Extracting canonical links from pasted HTML locally…");
        } else {
            if (input.empty()) { set_status("Paste one URL component to decode."); return; }
            Completion result;
            auto operation = links::percent_decode_url_component(input);
            if (const auto* error = std::get_if<nudglet::OperationError>(&operation)) result.error = *error;
            else result.decoded_component = std::get<std::string>(std::move(operation));
            finish(std::move(result), false);
        }
    }

    void prepare_resolution() {
        clear_report();
        invalidate_prepared_resolution();
        const std::string input = source_->value() == nullptr ? "" : source_->value();
        std::string parse_error;
        auto urls = parse_lines(input, links::kLinkRescueMaximumNetworkTargets,
                                kMaximumResolutionTextBytes, parse_error);
        if (!parse_error.empty()) { set_status(parse_error); return; }
        if (urls.empty()) { set_status("Paste at least one URL to review."); return; }
        std::size_t total_bytes = 0U;
        for (const auto& url : urls) {
            if (url.size() > links::kLinkRescueMaximumUrlBytes ||
                url.size() > kMaximumResolutionTextBytes - total_bytes) {
                set_status("Short-link resolution is limited to 20 URLs and 64 KiB of URL text; each URL is limited to 8 KiB.");
                return;
            }
            total_bytes += url.size();
        }
        auto options = link_options();
        options.detect_duplicate_parameters = false;
        auto cleaned = links::clean_link_urls(urls, options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&cleaned)) {
            set_status(error->message);
            return;
        }
        std::set<std::string, std::less<>> seen;
        std::size_t normalized_bytes = 0U;
        std::vector<std::string> prepared_targets;
        for (auto& item : std::get<std::vector<links::LinkRescueResult>>(cleaned)) {
            if (!seen.insert(item.url).second) continue;
            if (item.url.size() > kMaximumResolutionTextBytes - normalized_bytes) {
                invalidate_prepared_resolution();
                set_status("The normalized unique destinations exceed the 64 KiB resolution limit. Reduce the batch before requesting network access.");
                return;
            }
            normalized_bytes += item.url.size();
            prepared_targets.push_back(std::move(item.url));
        }
        prepared_duplicate_count_ = urls.size() - prepared_targets.size();
        if (prepared_targets.empty()) { set_status("No valid public URL destinations were prepared."); return; }
        resolution_review_.prepare(input, std::move(prepared_targets));
        const auto preview = format_link_rescue_review_targets(
            resolution_review_.targets(), kMaximumDisplayBytes);
        review_->value(preview.c_str());
        consent_->activate();
        consent_->value(0);
        resolve_->deactivate();
        std::string message = "Prepared ";
        message.append(std::to_string(resolution_review_.targets().size()))
            .append(" unique destination(s) offline. Review every URL above.");
        if (prepared_duplicate_count_ > 0U) {
            message.append(" ").append(std::to_string(prepared_duplicate_count_)).append(" duplicate destination(s) were omitted.");
        }
        set_status(message);
    }

    void consent_changed() {
        const std::string_view current_source = source_->value() == nullptr ? "" : source_->value();
        const bool accepted = consent_->value() != 0;
        const bool valid_review = resolution_review_.set_consent(current_source, accepted);
        if (valid_review && accepted) resolve_->activate();
        else {
            if (!valid_review) consent_->value(0);
            resolve_->deactivate();
        }
    }

    template <typename Work>
    void start_worker(Work work, std::string_view status) {
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
        }
        busy_ = true;
        set_controls(false);
        set_status(status);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token token) mutable {
            Completion completion;
            try {
                completion = work(token);
            } catch (const std::exception& exception) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    std::string("Link Rescue could not complete: ") + exception.what()};
            } catch (...) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "Link Rescue could not complete because of an unexpected error."};
            }
            {
                std::lock_guard lock(mutex_);
                completion_ = std::move(completion);
            }
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void start_resolution() {
        if (busy_) return;
        const std::string_view current_source = source_->value() == nullptr ? "" : source_->value();
        if (!resolution_review_.matches(current_source)) {
            invalidate_prepared_resolution();
            set_status("The reviewed destinations are stale. Prepare them again before resolving.");
            return;
        }
        if (!resolution_review_.consented_for(current_source) || consent_->value() == 0) {
            set_status("Explicit network consent is required before public URL requests.");
            return;
        }
        auto authorized_targets = resolution_review_.authorize_and_consume(current_source);
        if (!authorized_targets.has_value()) {
            set_status("Explicit network consent is required before public URL requests.");
            return;
        }
        auto targets = std::move(*authorized_targets);
        consent_->value(0);
        clear_report();
        start_worker([targets = std::move(targets)](std::stop_token token) {
            Completion result;
            const links::LinkRescueHopResolver resolver = [](std::string_view url, std::stop_token cancellation) {
                const auto response = links::perform_public_http_hop(url, true, std::chrono::seconds{15}, cancellation);
                if (const auto* error = std::get_if<nudglet::OperationError>(&response)) {
                    return nudglet::OperationResult<std::optional<std::string>>(*error);
                }
                const auto& hop = std::get<links::PublicHttpHopResponse>(response);
                if (hop.status_code < 100 || hop.status_code > 599) {
                    return nudglet::OperationResult<std::optional<std::string>>(nudglet::OperationError{
                        nudglet::OperationErrorCode::io_error, "The public host returned no valid HTTP status."});
                }
                if (hop.status_code >= 300 && hop.status_code < 400 && hop.status_code != 304) {
                    if (!hop.location.has_value()) {
                        return nudglet::OperationResult<std::optional<std::string>>(nudglet::OperationError{
                            nudglet::OperationErrorCode::io_error, "The redirect response did not include a Location."});
                    }
                    return nudglet::OperationResult<std::optional<std::string>>(hop.location);
                }
                return nudglet::OperationResult<std::optional<std::string>>(std::optional<std::string>{});
            };
            const links::LinkRescueResolutionOptions options{.user_confirmed_network_access = true};
            auto operation = links::resolve_short_links(targets, resolver, options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&operation)) result.error = *error;
            else result.resolved = std::get<std::vector<links::LinkRescueResolvedUrl>>(std::move(operation));
            return result;
        }, "Resolving reviewed URLs. Requests may take up to 15 seconds per hop; cancel remains available.");
    }

    void set_controls(bool enabled) {
        for (auto* widget : {static_cast<Fl_Widget*>(mode_), static_cast<Fl_Widget*>(source_),
                             static_cast<Fl_Widget*>(remove_tracking_), static_cast<Fl_Widget*>(detect_duplicates_),
                             static_cast<Fl_Widget*>(primary_), static_cast<Fl_Widget*>(view_),
                             static_cast<Fl_Widget*>(copy_), static_cast<Fl_Widget*>(previous_),
                             static_cast<Fl_Widget*>(next_), static_cast<Fl_Widget*>(consent_)}) {
            if (enabled) widget->activate(); else widget->deactivate();
        }
        if (enabled) {
            cancel_->deactivate();
            update_mode();
            if (!copy_text_.empty()) copy_->activate();
            consent_changed();
        } else {
            cancel_->activate();
            resolve_->deactivate();
        }
    }

    void poll() {
        std::optional<Completion> completion;
        {
            std::lock_guard lock(mutex_);
            if (completion_) {
                completion = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completion.has_value()) {
            Fl::repeat_timeout(kPollSeconds, poll_callback, this);
            return;
        }
        if (worker_.joinable()) worker_.join();
        busy_ = false;
        set_controls(true);
        finish(std::move(*completion), true);
    }

    void finish(Completion completion, bool was_background) {
        if (completion.error.has_value()) {
            const auto presentation = link_rescue_failure_presentation(completion.error->code, was_background);
            if (presentation.clear_report) {
                report_.reset();
                rows_->clear(); summary_->value(""); copy_text_.clear(); copy_->deactivate();
            }
            set_status(presentation.cancellation_message.empty()
                ? std::string_view(completion.error->message)
                : presentation.cancellation_message);
            refresh_rows();
            return;
        }
        report_ = std::move(completion);
        page_index_ = 0U;
        view_->value(0);
        make_copy_text();
        refresh_summary();
        refresh_rows();
        if (report_->cleaned.has_value()) {
            set_status("Local cleanup complete. Known tracking keys were removed only by the selected option; functional query parameters were retained.");
        } else if (report_->canonical.has_value()) {
            set_status("Canonical links were extracted from the pasted HTML only; no page was fetched.");
        } else if (report_->decoded_component.has_value()) {
            set_status("One URL component was decoded locally. Component boundaries were preserved.");
        } else if (report_->resolved.has_value()) {
            set_status("Network resolution complete. Results represent the bounded HTTP redirect chain observed during this run.");
        }
    }

    [[nodiscard]] std::vector<DuplicateReference> duplicate_references() const {
        std::vector<DuplicateReference> result;
        if (!report_ || !report_->cleaned) return result;
        std::size_t count = 0U;
        for (const auto& item : *report_->cleaned) count += item.duplicate_parameters.size();
        result.reserve(count);
        for (std::size_t row = 0U; row < report_->cleaned->size(); ++row) {
            const auto& duplicates = (*report_->cleaned)[row].duplicate_parameters;
            for (std::size_t duplicate = 0U; duplicate < duplicates.size(); ++duplicate) {
                result.push_back(DuplicateReference{row, duplicate});
            }
        }
        return result;
    }

    [[nodiscard]] std::size_t result_count() const {
        if (!report_) return 0U;
        if (view_->value() == 1 && report_->cleaned) {
            std::size_t count = 0U;
            for (const auto& item : *report_->cleaned) count += item.duplicate_parameters.size();
            return count;
        }
        if (report_->cleaned) return report_->cleaned->size();
        if (report_->canonical) return report_->canonical->url.has_value() ? 1U : 0U;
        if (report_->decoded_component) return 1U;
        if (report_->resolved) return report_->resolved->size();
        return 0U;
    }

    void refresh_summary() {
        if (!report_) { summary_->value(""); return; }
        std::string text;
        if (report_->cleaned) {
            std::size_t removed = 0U, duplicates = 0U;
            for (const auto& item : *report_->cleaned) {
                removed += item.removed_tracking_parameters;
                duplicates += item.duplicate_parameters.size();
            }
            text = "URLs processed: " + std::to_string(report_->cleaned->size()) +
                "  |  Tracking parameters removed: " + std::to_string(removed) +
                "  |  Repeated parameter names: " + std::to_string(duplicates) +
                "\nValues for duplicate parameters are not exposed by the core report.";
        } else if (report_->canonical) {
            text = "Canonical elements: " + std::to_string(report_->canonical->canonical_link_count) +
                "  |  Destination: " + (report_->canonical->url.has_value() ? "one normalized URL" : "none found");
        } else if (report_->decoded_component) {
            text = "Decoded component bytes: " + std::to_string(report_->decoded_component->size()) +
                "  |  This is one component, not a complete URL.";
        } else if (report_->resolved) {
            std::size_t redirects = 0U;
            for (const auto& item : *report_->resolved) redirects += item.redirect_count;
            text = "Destinations resolved: " + std::to_string(report_->resolved->size()) +
                "  |  Redirect hops observed: " + std::to_string(redirects) +
                "  |  Maximum: " + std::to_string(links::kLinkRescueMaximumRedirects) + " hops per URL.";
        }
        if (text.size() > kMaximumDisplayBytes) text.resize(kMaximumDisplayBytes);
        summary_->value(safe_display(text, kMaximumDisplayBytes).c_str());
    }

    void make_copy_text() {
        copy_text_.clear();
        if (!report_) { copy_->deactivate(); return; }
        if (report_->cleaned) {
            for (const auto& item : *report_->cleaned) {
                if (!copy_text_.empty()) copy_text_.push_back('\n');
                copy_text_.append(item.url);
            }
        } else if (report_->canonical && report_->canonical->url) {
            copy_text_ = *report_->canonical->url;
        } else if (report_->decoded_component) {
            copy_text_ = *report_->decoded_component;
        } else if (report_->resolved) {
            for (const auto& item : *report_->resolved) {
                if (!copy_text_.empty()) copy_text_.push_back('\n');
                copy_text_.append(item.final_url);
            }
        }
        if (copy_text_.empty()) copy_->deactivate(); else copy_->activate();
    }

    void refresh_rows() {
        if (rows_ == nullptr) return;
        rows_->clear();
        const bool duplicate_view = report_ && report_->cleaned && view_->value() == 1;
        if (report_ && report_->cleaned) {
            if (duplicate_view) {
                const auto references = duplicate_references();
                const auto start = page_index_ * kPageSize;
                const auto end = std::min(references.size(), start + kPageSize);
                for (std::size_t index = start; index < end; ++index) {
                    const auto ref = references[index];
                    const auto& item = (*report_->cleaned)[ref.result_index];
                    const auto& duplicate = item.duplicate_parameters[ref.duplicate_index];
                    std::string line = "URL "; line.append(std::to_string(ref.result_index + 1U));
                    line.append("  ").append(safe_display(duplicate.name, kMaximumSanitizedUrlBytes));
                    line.append("  (positions ").append(std::to_string(duplicate.first_occurrence));
                    line.append(" and ").append(std::to_string(duplicate.duplicate_occurrence)).append(")");
                    rows_->add(line.c_str());
                }
            } else {
                const auto start = page_index_ * kPageSize;
                const auto end = std::min(report_->cleaned->size(), start + kPageSize);
                for (std::size_t index = start; index < end; ++index) {
                    const auto& item = (*report_->cleaned)[index];
                    std::string line = std::to_string(index + 1U);
                    line.append("  ").append(safe_display(item.url, kMaximumSanitizedUrlBytes));
                    rows_->add(line.c_str());
                }
            }
        } else if (report_ && report_->canonical && report_->canonical->url) {
            rows_->add(safe_display(*report_->canonical->url, kMaximumSanitizedUrlBytes).c_str());
        } else if (report_ && report_->decoded_component) {
            rows_->add(safe_display(*report_->decoded_component, kMaximumSanitizedUrlBytes).c_str());
        } else if (report_ && report_->resolved) {
            const auto start = page_index_ * kPageSize;
            const auto end = std::min(report_->resolved->size(), start + kPageSize);
            for (std::size_t index = start; index < end; ++index) {
                const auto& item = (*report_->resolved)[index];
                std::string line = std::to_string(index + 1U);
                line.append("  ").append(safe_display(item.final_url, kMaximumSanitizedUrlBytes));
                line.append("  [").append(std::to_string(item.redirect_count)).append(" redirects]");
                rows_->add(line.c_str());
            }
        }
        const auto count = result_count();
        const auto pages = count == 0U ? 0U : (count + kPageSize - 1U) / kPageSize;
        const auto label = pages == 0U ? "No rows for this report" :
            "Page " + std::to_string(page_index_ + 1U) + " of " + std::to_string(pages) +
            "  —  " + std::to_string(count) + (duplicate_view ? " repeated parameters" : " results");
        page_label_->copy_label(label.c_str());
        if (pages == 0U || page_index_ == 0U) previous_->deactivate(); else previous_->activate();
        if (pages == 0U || page_index_ + 1U >= pages) next_->deactivate(); else next_->activate();
        if (report_ && report_->cleaned) view_->activate(); else view_->deactivate();
    }

    void copy_result() {
        if (copy_text_.empty() || copy_text_.size() > kMaximumClipboardBytes) {
            set_status("There is no copyable result or it exceeds the clipboard output limit.");
            return;
        }
        Fl::copy(copy_text_.data(), static_cast<int>(copy_text_.size()), 1);
        set_status("The result was copied to the system clipboard at your request.");
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::mode_changed: mode_changed(); break;
        case Action::input_changed: input_changed(); break;
        case Action::options_changed: options_changed(); break;
        case Action::consent_changed: consent_changed(); break;
        case Action::run_local: run_local(); break;
        case Action::prepare_resolution: prepare_resolution(); break;
        case Action::resolve_reviewed: start_resolution(); break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested. The current public request is interruptible and time-bounded.");
            }
            break;
        case Action::copy: copy_result(); break;
        case Action::previous:
            if (page_index_ > 0U) --page_index_;
            refresh_rows();
            break;
        case Action::next:
            if ((page_index_ + 1U) * kPageSize < result_count()) ++page_index_;
            refresh_rows();
            break;
        case Action::view_changed: page_index_ = 0U; refresh_rows(); break;
        case Action::result_selected: break;
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Choice* mode_{};
    Fl_Box* source_label_{};
    Fl_Multiline_Input* source_{};
    Fl_Check_Button* remove_tracking_{};
    Fl_Check_Button* detect_duplicates_{};
    Fl_Button* primary_{};
    Fl_Button* cancel_{};
    Fl_Button* copy_{};
    Fl_Box* review_label_{};
    Fl_Multiline_Input* review_{};
    Fl_Box* disclosure_{};
    Fl_Check_Button* consent_{};
    Fl_Button* resolve_{};
    Fl_Box* status_{};
    Fl_Multiline_Input* summary_{};
    Fl_Choice* view_{};
    Fl_Browser* rows_{};
    Fl_Button* previous_{};
    Fl_Box* page_label_{};
    Fl_Button* next_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    LinkRescueResolutionReview resolution_review_;
    std::size_t prepared_duplicate_count_{};
    std::optional<Completion> report_;
    std::string copy_text_;
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    std::size_t page_index_{};
    bool busy_{};
};

LinkRescueWorkspace::LinkRescueWorkspace(Fl_Tabs& parent)
    : impl_(std::make_unique<Impl>(parent)) {}
LinkRescueWorkspace::~LinkRescueWorkspace() = default;

} // namespace nudglet::desktop
