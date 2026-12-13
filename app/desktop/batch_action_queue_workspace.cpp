// SPDX-License-Identifier: GPL-3.0-only
#include "batch_action_queue_workspace.h"

#include "../cli/batch_action_queue_adapters.h"
#include "nudglet/diagnostics/batch_action_queue.h"
#include "nudglet/platform/process.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Progress.H>
#include <FL/Fl_Tabs.H>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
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

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

constexpr std::size_t kMaximumQueueItems = 1'000U;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumOptionValueBytes = 4'096U;
constexpr std::size_t kMaximumManifestBytes = 16U << 20U;
constexpr std::size_t kMaximumResultManifestBytes = 64U << 20U;
constexpr std::size_t kMaximumQueueMetadataBytes = 24U << 20U;
constexpr std::size_t kMaximumActionReportBytes = 8U << 20U;
constexpr double kProgressPollSeconds = 0.15;

constexpr std::array<std::string_view, 7U> kLayouts{
    "mono", "stereo", "3.0", "3.1", "quad", "5.0", "5.1"};
constexpr std::array<std::string_view, 6U> kSampleFormats{
    "u8", "s16le", "s24le", "s32le", "f32le", "f64le"};
// Adapter phases in their documented order; per-item progress is derived from these milestones.
constexpr std::string_view kPhaseLaunching = "Launching isolated diagnostic";
constexpr std::string_view kPhaseValidating = "Validating diagnostic report";
constexpr std::string_view kPhasePublishing = "Publishing per-item report";
constexpr std::array<std::string_view, 3U> kAdapterPhases{kPhaseLaunching, kPhaseValidating, kPhasePublishing};

struct QueueItem {
    std::string work_id;
    std::string operation_id;
    std::string input_reference;
    std::filesystem::path path;
    std::map<std::string, std::string, std::less<>> options;
    std::string state{"queued"};
    std::size_t attempts{};
    std::size_t phase_step{};
    std::string phase;
    std::string detail; // Latest bounded progress message or final outcome.
};

enum class Action { choose_inputs, add_inputs, remove_item, clear_queue, choose_profile,
                    choose_output_directory, choose_output_manifest, load_resume_manifest, run, cancel };

struct CallbackContext {
    void* owner{};
    Action action{};
};

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::string safe_label(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (const unsigned char byte : value) {
        if (byte == '\n' || byte == '\r' || byte == '\t' || byte < 0x20U || byte == 0x7fU)
            result.push_back(' ');
        else if (byte == '@')
            result.append("\\x40");
        else
            result.push_back(static_cast<char>(byte));
    }
    if (result.size() > 220U) {
        std::size_t end = 217U;
        while (end > 0U && end < result.size() &&
               (static_cast<unsigned char>(result[end]) & 0xc0U) == 0x80U) --end;
        result.resize(end);
        result.append("...");
    }
    return result;
}

[[nodiscard]] constexpr std::size_t adapter_phase_step(std::string_view phase) {
    for (std::size_t index = 0U; index < kAdapterPhases.size(); ++index)
        if (phase == kAdapterPhases[index]) return index + 1U;
    return 0U;
}

static_assert(adapter_phase_step(kAdapterPhases.back()) == kAdapterPhases.size());
static_assert(adapter_phase_step("") == 0U);

[[nodiscard]] bool parse_integer(const Fl_Input& input, std::size_t minimum,
                                 std::size_t maximum, std::size_t& result) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view value(raw);
    std::size_t parsed{};
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (error != std::errc{} || end != value.data() + value.size() || parsed < minimum || parsed > maximum)
        return false;
    result = parsed;
    return true;
}

[[nodiscard]] std::optional<std::string> input_reference_key(const std::filesystem::path& path) {
    std::error_code error;
    auto absolute = std::filesystem::absolute(path, error);
    if (error) return std::nullopt;
    absolute = absolute.lexically_normal();
    auto result = path_to_utf8(absolute);
#if defined(_WIN32)
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char value) {
        return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a')
                                           : static_cast<char>(value);
    });
#endif
    return result;
}

[[nodiscard]] bool valid_queue_identifier(std::string_view value) noexcept {
    if (value.empty() || value.size() > 128U ||
        !((value.front() >= 'a' && value.front() <= 'z') ||
          (value.front() >= 'A' && value.front() <= 'Z') ||
          (value.front() >= '0' && value.front() <= '9'))) return false;
    return std::all_of(value.begin() + 1, value.end(), [](char character) {
        return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
               (character >= '0' && character <= '9') || character == '.' || character == '_' || character == '-';
    });
}

Fl_Box* caption(int x, int y, int width, const char* label) {
    auto* value = new Fl_Box(x, y, width, 18, label);
    value->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    value->labelfont(FL_HELVETICA_BOLD);
    value->labelsize(12);
    return value;
}

Fl_Button* button(int x, int y, int width, const char* label, bool primary = false) {
    auto* value = new Fl_Button(x, y, width, 34, label);
    value->labelsize(12);
    if (primary) value->labelfont(FL_HELVETICA_BOLD);
    return value;
}

[[nodiscard]] nudglet::diagnostics::BatchActionExecutionFailure adapter_failure(
    nudglet::OperationErrorCode code, std::string message) {
    return {nudglet::OperationError{code, std::move(message)}, false};
}

[[nodiscard]] bool write_new_file_exclusive(const std::filesystem::path& path,
                                            std::string_view bytes) noexcept {
#if defined(_WIN32)
    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    bool written = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = static_cast<DWORD>(std::min<std::size_t>(
            bytes.size() - offset, static_cast<std::size_t>(std::numeric_limits<DWORD>::max())));
        DWORD actual = 0U;
        if (!::WriteFile(file, bytes.data() + offset, count, &actual, nullptr) || actual != count) {
            written = false;
            break;
        }
        offset += actual;
    }
    if (written) written = ::FlushFileBuffers(file) != 0;
    if (::CloseHandle(file) == 0) written = false;
    if (!written) (void)::DeleteFileW(path.c_str());
    return written;
#else
    const int file = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW,
                            S_IRUSR | S_IWUSR);
    if (file < 0) return false;
    bool written = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = ::write(file, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            written = false;
            break;
        }
        offset += static_cast<std::size_t>(count);
    }
    if (written && ::fsync(file) != 0) written = false;
    if (::close(file) != 0) written = false;
    if (!written) (void)::unlink(path.c_str());
    return written;
#endif
}

[[nodiscard]] std::optional<std::string> read_bounded_file(const std::filesystem::path& path,
                                                           std::size_t maximum_bytes) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size > maximum_bytes || size > std::numeric_limits<std::size_t>::max())
        return std::nullopt;
    std::ifstream input(path, std::ios::binary);
    if (!input) return std::nullopt;
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(size));
    std::array<char, 8192U> buffer{};
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = static_cast<std::size_t>(input.gcount());
        if (count > maximum_bytes - bytes.size()) return std::nullopt;
        bytes.append(buffer.data(), count);
    }
    if (input.bad() || bytes.size() != static_cast<std::size_t>(size)) return std::nullopt;
    return bytes;
}

[[nodiscard]] nudglet::diagnostics::BatchActionExecutorResult execute_registered_action(
    const nudglet::diagnostics::BatchActionInvocation& invocation,
    const std::filesystem::path& executable,
    const std::filesystem::path& output_directory,
    const std::vector<std::filesystem::path>& protected_inputs) {
    using namespace nudglet::diagnostics;
    const auto arguments = nudglet::batch_action_queue::registered_action_arguments(invocation);
    if (!arguments) return adapter_failure(nudglet::OperationErrorCode::invalid_input,
        "The queue item does not match a registered action adapter and its supported options.");
    nudglet::platform::ProcessRunOptions process_options;
    process_options.maximum_stdout_bytes = kMaximumActionReportBytes;
    process_options.capture_standard_error = true;
    process_options.maximum_stderr_bytes = 1U << 20U;
    process_options.timeout = std::chrono::minutes{10};
    const auto process = nudglet::platform::run_process(executable, *arguments, process_options,
                                                        invocation.cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&process))
        return BatchActionExecutionFailure{*error,
            error->code == nudglet::OperationErrorCode::io_error &&
            !invocation.cancellation.stop_requested()};
    if (invocation.report_phase) invocation.report_phase(kPhaseValidating);
    const auto& result = std::get<nudglet::platform::ProcessRunResult>(process);
    const auto parsed = nlohmann::json::parse(result.standard_output, nullptr, false);
    if ((result.exit_code != 0 && result.exit_code != 1) || parsed.is_discarded() ||
        !parsed.is_object() || parsed.contains("error"))
        return adapter_failure(nudglet::OperationErrorCode::invalid_input,
            "The registered local diagnostic did not return a successful structured report.");

    const auto result_path = output_directory / path_from_utf8(invocation.work_id + ".json");
    std::error_code filesystem_error;
    for (const auto& input_path : protected_inputs) {
        filesystem_error.clear();
        if (std::filesystem::equivalent(input_path, result_path, filesystem_error))
            return adapter_failure(nudglet::OperationErrorCode::invalid_input,
                "A result path conflicts with a selected input file.");
        if (filesystem_error && filesystem_error != std::errc::no_such_file_or_directory)
            return adapter_failure(nudglet::OperationErrorCode::io_error,
                "The result path could not be safely compared with selected inputs.");
    }
    filesystem_error.clear();
    const auto directory_status = std::filesystem::symlink_status(output_directory, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(directory_status) ||
        !std::filesystem::is_directory(directory_status))
        return adapter_failure(nudglet::OperationErrorCode::invalid_input,
            "The selected result folder is no longer an ordinary directory.");

    const auto output_bytes = result.standard_output;
    if (invocation.report_phase) invocation.report_phase(kPhasePublishing);
    if (output_bytes.empty() || output_bytes.size() > kMaximumActionReportBytes ||
        !write_new_file_exclusive(result_path, output_bytes))
        return adapter_failure(nudglet::OperationErrorCode::io_error,
            "A no-overwrite result report could not be written.");
    const auto persisted = read_bounded_file(result_path, kMaximumActionReportBytes);
    const auto persisted_json = persisted
        ? nlohmann::json::parse(*persisted, nullptr, false) : nlohmann::json{};
    if (!persisted || persisted_json.is_discarded() || persisted_json != parsed)
        return adapter_failure(nudglet::OperationErrorCode::io_error,
            "The saved result report did not pass read-back validation.");
    return BatchActionExecutionSuccess{{nudglet::OutputArtifact{
        result_path, "application/json", output_bytes.size(), true}}};
}

[[nodiscard]] std::string serialize_result_manifest(
    const nudglet::diagnostics::BatchActionQueueReport& report,
    const std::vector<nudglet::diagnostics::BatchActionWorkItem>& work_items) {
    nlohmann::json request_items = nlohmann::json::array();
    for (const auto& work_item : work_items) {
        nlohmann::json inputs = nlohmann::json::array();
        for (const auto& input : work_item.inputs) {
            inputs.push_back({{"reference", input.reference}, {"path", path_to_utf8(input.path)}});
        }
        request_items.push_back({{"work_id", work_item.work_id}, {"operation_id", work_item.operation_id},
            {"inputs", std::move(inputs)}, {"options", work_item.options},
            {"resource_keys", work_item.resource_keys}});
    }
    nlohmann::json items = nlohmann::json::array();
    for (const auto& item : report.manifest.items) {
        nlohmann::json outputs = nlohmann::json::array();
        for (const auto& output : item.outputs) outputs.push_back({
            {"path", path_to_utf8(output.path)}, {"media_type", output.media_type},
            {"size_bytes", output.size_bytes}, {"verified", output.verified}});
        nlohmann::json prior_outcomes = nlohmann::json::array();
        for (const auto& prior : item.prior_outcomes) {
            prior_outcomes.push_back({{"state", to_string(prior.state)}, {"attempts", prior.attempts},
                {"error_code", prior.error_code ? nlohmann::json(nudglet::to_string(*prior.error_code)) : nlohmann::json(nullptr)},
                {"failure_summary", prior.failure_summary}});
        }
        items.push_back({{"work_id", item.work_id}, {"operation_id", item.operation_id},
            {"input_references", item.input_references}, {"state", to_string(item.state)},
            {"attempts", item.attempts},
            {"error_code", item.error_code ? nlohmann::json(nudglet::to_string(*item.error_code)) : nlohmann::json(nullptr)},
            {"failure_summary", item.failure_summary}, {"retry_is_safe", item.retry_is_safe},
            {"prior_outcomes", std::move(prior_outcomes)}, {"outputs", std::move(outputs)}});
    }
    const nlohmann::json saved_request{{"schema_version", 1}, {"items", std::move(request_items)}};
    if (saved_request.dump().size() > nudglet::diagnostics::kBatchActionQueueMaximumRequestMetadataBytes)
        return {};
    const nlohmann::json document{{"schema_version", report.manifest.schema_version},
        {"request", saved_request},
        {"succeeded_count", report.succeeded_count}, {"failed_count", report.failed_count},
        {"cancelled_count", report.cancelled_count}, {"output_count", report.output_count},
        {"declared_output_bytes", report.declared_output_bytes},
        {"cancellation_requested", report.cancellation_requested}, {"items", std::move(items)}};
    return document.dump(2) + "\n";
}

} // namespace

class BatchActionQueueWorkspace::Impl final {
public:
    Impl(Fl_Tabs& parent_tabs, OperationActivity operation_activity)
        : parent_tabs_(&parent_tabs), operation_activity_(std::move(operation_activity)) {
        build_page();
    }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        queue_cancellation_.request_stop();
        if (queue_worker_.joinable()) queue_worker_.join();
        if (activity_reserved_ && operation_activity_) (void)operation_activity_(false);
        for (const auto& context : contexts_) delete context;
        if (page_ != nullptr && parent_tabs_ != nullptr) {
            parent_tabs_->remove(page_);
            delete page_;
        }
    }

private:
    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 22;
        const int full = std::max(120, width - 44);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Batch Action Queue");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 26, full, 56,
            "Queue bounded local diagnostics over selected files or load a saved result manifest to resume. Fourteen registered adapters use fixed local CLI arguments; no shell or script is evaluated. Live item states, adapter phases, retries, cancellation, completion coverage, and result counts appear here.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);

        caption(left, y + 87, 220, "Registered local action");
        action_choice_ = new Fl_Choice(left, y + 108, 270, 32);
        for (const auto& action : nudglet::batch_action_queue::kRegisteredActions)
            action_choice_->add(action.label.data());
        action_choice_->value(0);
        action_choice_->callback(action_changed_callback, this);

        const int option_x = left + 282;
        profile_input_ = new Fl_Input(option_x, y + 108, std::max(80, full - 610), 32, "Profile");
        profile_input_->align(FL_ALIGN_LEFT);
        profile_input_->maximum_size(static_cast<int>(kMaximumOptionValueBytes));
        profile_input_->deactivate();
        profile_button_ = button(option_x + std::max(80, full - 610) + 8, y + 108, 110, "Choose profile");
        profile_button_->deactivate();
        mime_caption_ = caption(option_x, y + 142, std::max(120, full - 282), "Declared MIME (optional)");
        mime_input_ = new Fl_Input(option_x, y + 160, std::max(120, full - 282), 30);
        mime_input_->maximum_size(256);
        mime_input_->deactivate();
        layout_caption_ = caption(option_x, y + 142, 122, "Channel layout");
        source_caption_ = caption(option_x + 128, y + 142, 104, "Source");
        format_caption_ = caption(option_x + 238, y + 142, 136, "Sample format");
        sample_rate_caption_ = caption(option_x + 380, y + 142, 100, "Sample rate");
        target_caption_ = caption(option_x, y + 142, 190, "Compatibility target");
        layout_choice_ = new Fl_Choice(option_x, y + 160, 122, 30);
        for (const auto value : kLayouts) layout_choice_->add(value.data());
        layout_choice_->value(1);
        source_choice_ = new Fl_Choice(option_x + 128, y + 160, 104, 30);
        source_choice_->add("WAVE");
        source_choice_->add("Raw PCM");
        source_choice_->value(0);
        source_choice_->callback(source_changed_callback, this);
        sample_format_choice_ = new Fl_Choice(option_x + 238, y + 160, 136, 30);
        for (const auto value : kSampleFormats) sample_format_choice_->add(value.data());
        sample_format_choice_->value(1);
        sample_rate_input_ = new Fl_Input(option_x + 380, y + 160, 100, 30);
        sample_rate_input_->maximum_size(6);
        sample_rate_input_->value("48000");
        target_choice_ = new Fl_Choice(option_x, y + 160, 190, 30);
        target_choice_->add("MP4");
        target_choice_->add("WebM");
        target_choice_->value(0);
        layout_choice_->hide();
        source_choice_->hide();
        sample_format_choice_->hide();
        sample_rate_input_->hide();
        target_choice_->hide();
        layout_caption_->hide();
        source_caption_->hide();
        format_caption_->hide();
        sample_rate_caption_->hide();
        target_caption_->hide();
        mime_caption_->hide();

        add_button_ = button(left, y + 199, 160, "Add selected files", true);
        choose_button_ = button(left + 168, y + 199, 146, "Choose files…");
        remove_button_ = button(left + 322, y + 199, 144, "Remove selected");
        clear_button_ = button(left + 474, y + 199, 118, "Clear queue");
        status_ = new Fl_Box(left + 602, y + 199, std::max(100, full - 602), 34,
                             "Add one task per selected file.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);

        caption(left, y + 237, full, "Queue items — identifiers and selected file names are shown locally");
        queue_browser_ = new Fl_Hold_Browser(left, y + 259, full, std::max(72, height - 533));
        queue_browser_->textsize(12);
        queue_browser_->callback(queue_changed_callback, this);

        const int bottom = y + height - 258;
        caption(left, bottom, full, "Result destinations");
        output_directory_input_ = new Fl_Input(left, bottom + 21, std::max(120, full - 130), 30,
                                                "Existing output folder");
        output_directory_input_->align(FL_ALIGN_LEFT);
        output_directory_input_->maximum_size(static_cast<int>(kMaximumPathBytes));
        output_directory_button_ = button(left + std::max(120, full - 120), bottom + 21, 120, "Choose folder…");
        output_manifest_input_ = new Fl_Input(left, bottom + 58, std::max(120, full - 130), 30,
                                               "New result manifest");
        output_manifest_input_->align(FL_ALIGN_LEFT);
        output_manifest_input_->maximum_size(static_cast<int>(kMaximumPathBytes));
        output_manifest_button_ = button(left + std::max(120, full - 120), bottom + 58, 120, "Save manifest…");

        const int controls_y = bottom + 96;
        concurrency_input_ = new Fl_Input(left + 108, controls_y, 54, 28, "Parallel");
        concurrency_input_->value("1");
        attempts_input_ = new Fl_Input(left + 267, controls_y, 54, 28, "Attempts");
        attempts_input_->value("1");
        backoff_input_ = new Fl_Input(left + 429, controls_y, 74, 28, "Retry wait ms");
        backoff_input_->value("0");
        auto* retry_note = new Fl_Box(left + 514, controls_y, std::max(100, full - 514), 28,
            "Retries require an adapter to mark replay as safe.");
        retry_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        retry_note->labelsize(11);

        const int detail_width = std::max(120, full - 214);
        status_detail_ = new Fl_Box(left, y + height - 122, detail_width, 32,
            "Select an existing result folder and a new manifest path. Item reports and the final manifest use exclusive no-overwrite publication with read-back validation.");
        status_detail_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_detail_->labelsize(12);
        progress_ = new Fl_Progress(left + detail_width + 8, y + height - 116,
                                    std::max(80, full - detail_width - 8), 20);
        progress_->minimum(0.0F);
        progress_->maximum(100.0F);
        progress_->value(0.0F);
        run_button_ = button(left, y + height - 82, 190, "Run queued actions", true);
        cancel_button_ = button(left + 198, y + height - 82, 120, "Cancel queue");
        resume_button_ = button(left + 326, y + height - 82, 190, "Load saved queue…");
        cancel_button_->deactivate();

        bind(choose_button_, Action::choose_inputs);
        bind(add_button_, Action::add_inputs);
        bind(remove_button_, Action::remove_item);
        bind(clear_button_, Action::clear_queue);
        bind(profile_button_, Action::choose_profile);
        bind(output_directory_button_, Action::choose_output_directory);
        bind(output_manifest_button_, Action::choose_output_manifest);
        bind(run_button_, Action::run);
        bind(cancel_button_, Action::cancel);
        bind(resume_button_, Action::load_resume_manifest);
        page_->end();
        parent_tabs_->end();
        update_queue_controls();
    }

    void bind(Fl_Button* widget, Action action) {
        auto* context = new CallbackContext{this, action};
        contexts_.push_back(context);
        widget->callback(action_callback, context);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<CallbackContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->handle(context->action);
    }

    static void action_changed_callback(Fl_Widget*, void* data) {
        if (data != nullptr) static_cast<Impl*>(data)->update_action_options();
    }

    static void queue_changed_callback(Fl_Widget*, void* data) {
        if (data != nullptr) static_cast<Impl*>(data)->update_queue_controls();
    }

    static void source_changed_callback(Fl_Widget*, void* data) {
        if (data != nullptr) static_cast<Impl*>(data)->update_loudness_options();
    }

    void set_status(std::string_view message) {
        const auto safe = safe_label(message);
        status_->copy_label(safe.c_str());
    }

    void set_status_detail(std::string_view message) {
        const auto safe = safe_label(message);
        status_detail_->copy_label(safe.c_str());
    }

    void update_action_options() {
        const auto selected = action_choice_->value();
        const bool needs_profile = selected == 3;
        const bool accepts_mime = selected == 4;
        const bool is_loudness = selected == 5;
        const bool is_compatibility = selected == 6;
        if (needs_profile) {
            profile_input_->activate();
            profile_button_->activate();
        } else {
            profile_input_->deactivate();
            profile_button_->deactivate();
        }
        mime_input_->hide();
        mime_input_->deactivate();
        mime_caption_->hide();
        if (accepts_mime) {
            mime_input_->show();
            mime_caption_->show();
            mime_input_->activate();
        }
        layout_choice_->hide();
        source_choice_->hide();
        sample_format_choice_->hide();
        sample_rate_input_->hide();
        target_choice_->hide();
        layout_caption_->hide();
        source_caption_->hide();
        format_caption_->hide();
        sample_rate_caption_->hide();
        target_caption_->hide();
        if (is_loudness) {
            layout_caption_->show();
            source_caption_->show();
            layout_choice_->show();
            source_choice_->show();
            layout_choice_->activate();
            source_choice_->activate();
            update_loudness_options();
        }
        if (is_compatibility) {
            target_caption_->show();
            target_choice_->show();
            target_choice_->activate();
        }
        if (needs_profile)
            set_status("PDF Submission Preflight needs a local JSON profile.");
        else if (accepts_mime)
            set_status("Declared MIME is optional for File Identity.");
        else if (is_loudness)
            set_status("Confirm the channel order. Raw PCM also needs its format and sample rate.");
        else if (is_compatibility)
            set_status("Choose MP4 or WebM as the compatibility target.");
        else
            set_status("This action accepts no extra options.");
    }

    void update_loudness_options() {
        const bool raw_pcm = source_choice_->value() == 1;
        if (raw_pcm) {
            format_caption_->show();
            sample_rate_caption_->show();
            sample_format_choice_->show();
            sample_rate_input_->show();
            sample_format_choice_->activate();
            sample_rate_input_->activate();
        } else {
            format_caption_->hide();
            sample_rate_caption_->hide();
            sample_format_choice_->hide();
            sample_rate_input_->hide();
            sample_format_choice_->deactivate();
            sample_rate_input_->deactivate();
        }
    }

    [[nodiscard]] std::optional<std::filesystem::path> choose_path(
        int type, const char* title, const char* filter = nullptr) {
        Fl_Native_File_Chooser chooser;
        chooser.title(title);
        chooser.type(type);
        if (filter != nullptr) chooser.filter(filter);
        chooser.options(Fl_Native_File_Chooser::USE_FILTER_EXT);
        const int result = chooser.show();
        if (result == 1) set_status(chooser.errmsg() == nullptr ? "The file chooser failed." : chooser.errmsg());
        if (result != 0 || chooser.filename() == nullptr) return std::nullopt;
        try {
            return path_from_utf8(chooser.filename());
        } catch (const std::exception&) {
            set_status("The selected path is not valid UTF-8.");
            return std::nullopt;
        }
    }

    void choose_inputs() {
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose local files for the action queue");
        chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
        chooser.filter("Local files\t*");
        chooser.options(Fl_Native_File_Chooser::USE_FILTER_EXT);
        const int result = chooser.show();
        if (result == 1) {
            set_status(chooser.errmsg() == nullptr ? "The file chooser failed." : chooser.errmsg());
            return;
        }
        if (result != 0) return;
        pending_paths_.clear();
        for (int index = 0; index < chooser.count() && pending_paths_.size() < kMaximumQueueItems; ++index) {
            const char* raw = chooser.filename(index);
            if (raw == nullptr) continue;
            std::filesystem::path path;
            try {
                path = path_from_utf8(raw);
            } catch (const std::exception&) {
                continue;
            }
            if (path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) continue;
            pending_paths_.push_back(std::move(path));
        }
        set_status("Selected " + std::to_string(pending_paths_.size()) +
                   " file(s). Choose Add selected files to create queue entries.");
    }

    [[nodiscard]] bool selected_file_is_safe(const std::filesystem::path& path) const {
        if (path.native().size() > 4'096U) return false;
        std::error_code error;
        const auto status = std::filesystem::symlink_status(path, error);
        return !error && !std::filesystem::is_symlink(status) && std::filesystem::is_regular_file(status);
    }

    void add_inputs() {
        if (pending_paths_.empty()) {
            set_status("Choose one or more files first.");
            return;
        }
        const auto action_index = action_choice_->value();
        if (action_index < 0 || static_cast<std::size_t>(action_index) >=
            nudglet::batch_action_queue::kRegisteredActions.size()) {
            set_status("Choose a registered action.");
            return;
        }
        std::string profile;
        std::string declared_mime;
        std::string selected_layout;
        std::string selected_target;
        std::string sample_format_name;
        std::string sample_rate_value;
        if (action_index == 3) {
            const char* raw = profile_input_->value();
            if (raw == nullptr || raw[0] == '\0') {
                set_status("Choose the JSON profile required by PDF Submission Preflight.");
                return;
            }
            profile = raw;
            if (profile.size() > kMaximumOptionValueBytes ||
                profile.find_first_of("\r\n\t") != std::string::npos) {
                set_status("The selected profile path exceeds the path limit.");
                return;
            }
            std::filesystem::path profile_path;
            try {
                profile_path = path_from_utf8(profile);
            } catch (const std::exception&) {
                set_status("The selected profile path is not valid UTF-8.");
                return;
            }
            if (!selected_file_is_safe(profile_path)) {
                set_status("The selected profile must be an existing ordinary file, not a link.");
                return;
            }
        } else if (action_index == 4) {
            const char* raw = mime_input_->value();
            if (raw != nullptr) declared_mime = raw;
            if (declared_mime.size() > 256U || declared_mime.find_first_of("\r\n\t") != std::string::npos) {
                set_status("Declared MIME must be at most 256 characters on one line.");
                return;
            }
        } else if (action_index == 5) {
            const int layout_index = layout_choice_->value();
            if (layout_index < 0 || static_cast<std::size_t>(layout_index) >= kLayouts.size()) {
                set_status("Choose a supported channel layout.");
                return;
            }
            selected_layout = std::string(kLayouts[static_cast<std::size_t>(layout_index)]);
            if (source_choice_->value() == 1) {
                const int format_index = sample_format_choice_->value();
                std::size_t sample_rate{};
                if (format_index < 0 || static_cast<std::size_t>(format_index) >= kSampleFormats.size() ||
                    !parse_integer(*sample_rate_input_, 8'000U, 192'000U, sample_rate)) {
                    set_status("Raw PCM needs a supported sample format and a sample rate from 8,000 to 192,000 Hz.");
                    return;
                }
                sample_format_name = std::string(kSampleFormats[static_cast<std::size_t>(format_index)]);
                sample_rate_value = std::to_string(sample_rate);
            }
        } else if (action_index == 6) {
            const int target_index = target_choice_->value();
            if (target_index < 0 || target_index > 1) {
                set_status("Choose MP4 or WebM as the compatibility target.");
                return;
            }
            selected_target = target_index == 0 ? "mp4" : "webm";
        }
        const auto requested_count = pending_paths_.size();
        previous_manifest_.reset();
        resume_manifest_path_.clear();
        std::size_t added = 0U;
        for (const auto& path : pending_paths_) {
            if (items_.size() >= kMaximumQueueItems) break;
            if (!selected_file_is_safe(path)) continue;
            const auto path_key = input_reference_key(path);
            if (!path_key || path_key->empty()) continue;
            auto found = std::find_if(input_references_.begin(), input_references_.end(),
                [&](const auto& item) { return item.first == *path_key; });
            if (found == input_references_.end()) {
                std::string reference;
                do {
                    reference = "input-" + padded_id(next_reference_id_++);
                } while (std::any_of(input_references_.begin(), input_references_.end(), [&](const auto& item) {
                    return item.second == reference;
                }));
                input_references_.emplace_back(*path_key, reference);
                found = std::prev(input_references_.end());
            }
            QueueItem item;
            do {
                item.work_id = "work-" + padded_id(next_work_id_++);
            } while (std::any_of(items_.begin(), items_.end(), [&](const QueueItem& queued) {
                return queued.work_id == item.work_id;
            }));
            item.operation_id = std::string(
                nudglet::batch_action_queue::kRegisteredActions[static_cast<std::size_t>(action_index)].operation_id);
            item.input_reference = found->second;
            item.path = path;
            if (action_index == 3) item.options.emplace("profile", profile);
            if (action_index == 4 && !declared_mime.empty()) item.options.emplace("declared_mime", declared_mime);
            if (action_index == 5) {
                item.options.emplace("layout", selected_layout);
                if (source_choice_->value() == 1) {
                    item.options.emplace("source", "raw");
                    item.options.emplace("sample_format", sample_format_name);
                    item.options.emplace("sample_rate", sample_rate_value);
                } else {
                    item.options.emplace("source", "wave");
                }
            }
            if (action_index == 6) item.options.emplace("target", selected_target);
            items_.push_back(std::move(item));
            ++added;
        }
        pending_paths_.clear();
        refresh_queue();
        if (added == 0U) {
            set_status("No eligible ordinary files were added; missing files and symbolic links are rejected.");
        } else if (added < requested_count) {
            set_status("Added " + std::to_string(added) + " queue item(s); missing files and symbolic links were skipped.");
        } else {
            set_status("Added " + std::to_string(added) + " queue item(s). Inputs are not modified by this queue.");
        }
    }

    [[nodiscard]] static std::string padded_id(std::size_t value) {
        auto text = std::to_string(value);
        if (text.size() < 6U) text.insert(0U, 6U - text.size(), '0');
        return text;
    }

    [[nodiscard]] std::string item_label(const QueueItem& item, std::size_t index) const {
        const auto name = path_to_utf8(item.path.filename());
        const auto& registered_actions = nudglet::batch_action_queue::kRegisteredActions;
        const auto action = std::find_if(registered_actions.begin(), registered_actions.end(), [&](const auto& entry) {
            return entry.operation_id == item.operation_id;
        });
        std::string label = padded_id(index + 1U) + "   " + item.work_id + "   ";
        label.append(action == registered_actions.end() ? "Unknown action" : action->label);
        label.append("   —   ").append(safe_label(name));
        label.append("   [").append(item.state);
        if (item.attempts != 0U) label.append(" • attempt ").append(std::to_string(item.attempts));
        if (item.state == "running") {
            if (item.phase_step != 0U) {
                label.append(" • phase ").append(std::to_string(item.phase_step)).append("/")
                    .append(std::to_string(kAdapterPhases.size()));
            }
            if (!item.phase.empty()) label.append(" • ").append(item.phase);
            else if (!item.detail.empty()) label.append(" • ").append(item.detail);
        } else if (!item.detail.empty()) {
            label.append(" • ").append(item.detail);
        }
        label.push_back(']');
        if (item.options.contains("profile")) label.append("   (profile selected)");
        if (item.options.contains("declared_mime")) label.append("   (MIME declared)");
        return label;
    }

    void apply_progress(std::size_t index, const nudglet::diagnostics::BatchActionQueueProgress& event) {
        if (index >= items_.size()) return;
        auto& item = items_[index];
        item.state = std::string(nudglet::diagnostics::to_string(event.state));
        item.attempts = event.attempt;
        item.detail = safe_label(event.message);
        if (event.state == nudglet::diagnostics::BatchActionItemState::running) {
            item.phase = safe_label(event.phase);
            item.phase_step = adapter_phase_step(event.phase);
        } else {
            item.phase.clear();
            item.phase_step = 0U;
        }
        queue_browser_->text(static_cast<int>(index) + 1, item_label(item, index).c_str());
    }

    void refresh_queue() {
        const int selected = queue_browser_->value();
        const int top = queue_browser_->topline();
        queue_browser_->clear();
        for (std::size_t index = 0U; index < items_.size(); ++index) {
            const auto label = item_label(items_[index], index);
            queue_browser_->add(label.c_str());
        }
        if (selected > 0 && static_cast<std::size_t>(selected) <= items_.size())
            queue_browser_->value(selected);
        if (top > 0 && static_cast<std::size_t>(top) <= items_.size())
            queue_browser_->topline(top);
        update_queue_controls();
    }

    void update_queue_controls() {
        const bool editable = !queue_running_;
        const bool has_selected = queue_browser_->value() > 0 &&
            static_cast<std::size_t>(queue_browser_->value()) <= items_.size();
        if (editable && has_selected) remove_button_->activate(); else remove_button_->deactivate();
        if (editable && !items_.empty()) clear_button_->activate(); else clear_button_->deactivate();
        if (editable && !items_.empty()) run_button_->activate(); else run_button_->deactivate();
        if (editable) resume_button_->activate(); else resume_button_->deactivate();
        if (queue_running_) cancel_button_->activate(); else cancel_button_->deactivate();
    }

    void remove_selected() {
        if (queue_running_) return;
        const int selected = queue_browser_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > items_.size()) return;
        previous_manifest_.reset();
        resume_manifest_path_.clear();
        items_.erase(items_.begin() + (selected - 1));
        refresh_queue();
        set_status("Selected item removed. Existing input files remain unchanged.");
    }

    void clear_queue() {
        if (queue_running_) return;
        items_.clear();
        previous_manifest_.reset();
        resume_manifest_path_.clear();
        input_references_.clear();
        next_work_id_ = 1U;
        next_reference_id_ = 1U;
        refresh_queue();
        set_status("The in-memory queue is empty.");
    }

    [[nodiscard]] std::optional<std::string> serialize_queue() const {
        if (items_.empty() || items_.size() > kMaximumQueueItems ||
            items_.size() > nudglet::diagnostics::kBatchActionQueueMaximumWorkItems) return std::nullopt;
        nlohmann::json manifest = nlohmann::json::object();
        manifest["schema_version"] = 1;
        manifest["items"] = nlohmann::json::array();
        std::size_t metadata_bytes = 0U;
        const auto add_metadata = [&metadata_bytes](std::size_t amount) {
            if (amount > kMaximumQueueMetadataBytes || metadata_bytes > kMaximumQueueMetadataBytes - amount)
                return false;
            metadata_bytes += amount;
            return true;
        };
        for (const auto& item : items_) {
            const auto path = path_to_utf8(item.path);
            const auto native_path_units = item.path.native().size();
            if (path.empty() || path.size() > kMaximumPathBytes ||
                native_path_units > kMaximumQueueMetadataBytes / sizeof(std::filesystem::path::value_type) ||
                !add_metadata(native_path_units * sizeof(std::filesystem::path::value_type)) ||
                !add_metadata(item.work_id.size()) || !add_metadata(item.operation_id.size()) ||
                !add_metadata(item.input_reference.size())) return std::nullopt;
            for (const auto& [key, value] : item.options) {
                if (!add_metadata(key.size()) || !add_metadata(value.size())) return std::nullopt;
            }
            const nlohmann::json input{{"reference", item.input_reference}, {"path", path}};
            nlohmann::json row{{"work_id", item.work_id}, {"operation_id", item.operation_id},
                               {"options", item.options}, {"resource_keys", nlohmann::json::array()}};
            row["inputs"] = nlohmann::json::array({input});
            manifest["items"].push_back(std::move(row));
        }
        try {
            auto text = manifest.dump(2);
            if (text.empty() || text.size() > kMaximumManifestBytes) return std::nullopt;
            return text;
        } catch (const nlohmann::json::exception&) {
            return std::nullopt;
        }
    }

    void choose_directory() {
        const auto selected = choose_path(Fl_Native_File_Chooser::BROWSE_DIRECTORY, "Choose an existing result folder");
        if (!selected) return;
        std::error_code error;
        const auto status = std::filesystem::symlink_status(*selected, error);
        if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status)) {
            set_status("Choose an existing ordinary directory, not a symbolic link.");
            return;
        }
        const auto utf8 = path_to_utf8(*selected);
        if (utf8.size() > kMaximumPathBytes) {
            set_status("The selected output directory path exceeds the path limit.");
            return;
        }
        output_directory_input_->value(utf8.c_str());
    }

    void choose_output_manifest() {
        const auto selected = choose_path(Fl_Native_File_Chooser::BROWSE_SAVE_FILE,
            "Choose a new output manifest path", "JSON manifest\t*.json");
        if (!selected) return;
        const auto utf8 = path_to_utf8(*selected);
        if (utf8.size() > kMaximumPathBytes) {
            set_status("The selected manifest path exceeds the path limit.");
            return;
        }
        output_manifest_input_->value(utf8.c_str());
    }

    void load_resume_manifest() {
        if (queue_running_) return;
        const auto selected = choose_path(Fl_Native_File_Chooser::BROWSE_FILE,
            "Choose a saved version-2 queue result manifest", "JSON manifest\t*.json");
        if (!selected) return;
        if (!selected_file_is_safe(*selected)) {
            set_status_detail("Choose an existing ordinary result manifest, not a symbolic link.");
            return;
        }
        const auto text = read_bounded_file(*selected, kMaximumResultManifestBytes);
        if (!text) {
            set_status_detail("The selected result manifest could not be read within its size limit.");
            return;
        }
        const auto document = nlohmann::json::parse(*text, nullptr, false);
        const auto known_keys = [](const nlohmann::json& value,
                                   std::initializer_list<std::string_view> keys) {
            if (!value.is_object()) return false;
            for (const auto& entry : value.items()) {
                if (std::find(keys.begin(), keys.end(), entry.key()) == keys.end()) return false;
            }
            return true;
        };
        const auto unsigned_value = [](const nlohmann::json& value, std::uintmax_t& result) {
            if (value.is_number_unsigned()) {
                result = value.get<std::uintmax_t>();
                return true;
            }
            if (!value.is_number_integer()) return false;
            const auto parsed = value.get<std::int64_t>();
            if (parsed < 0) return false;
            result = static_cast<std::uintmax_t>(parsed);
            return true;
        };
        if (document.is_discarded() ||
            !known_keys(document, {"schema_version", "request", "succeeded_count", "failed_count",
                "cancelled_count", "output_count", "declared_output_bytes", "cancellation_requested", "items"}) ||
            !document.contains("schema_version") || document["schema_version"] !=
                nudglet::diagnostics::kBatchActionQueueResultManifestSchemaVersion ||
            !document.contains("request") || !known_keys(document["request"], {"schema_version", "items"}) ||
            !document["request"].contains("schema_version") || document["request"]["schema_version"] != 1 ||
            !document["request"].contains("items") || !document["request"]["items"].is_array() ||
            document["request"]["items"].empty() || document["request"]["items"].size() > kMaximumQueueItems ||
            document["request"].dump().size() > kMaximumManifestBytes ||
            !document.contains("items") || !document["items"].is_array() ||
            document["items"].size() != document["request"]["items"].size() ||
            !document.contains("succeeded_count") || !document.contains("failed_count") ||
            !document.contains("cancelled_count") || !document.contains("output_count") ||
            !document.contains("declared_output_bytes") || !document.contains("cancellation_requested") ||
            !document["cancellation_requested"].is_boolean()) {
            set_status_detail("The selected manifest is not a supported, bounded resumable queue result.");
            return;
        }

        using namespace nudglet::diagnostics;
        std::vector<QueueItem> restored_items;
        std::vector<std::pair<std::string, std::string>> restored_references;
        BatchActionManifest restored_manifest;
        restored_manifest.schema_version = kBatchActionQueueResultManifestSchemaVersion;
        restored_items.reserve(document["items"].size());
        restored_manifest.items.reserve(document["items"].size());
        std::size_t succeeded_count = 0U;
        std::size_t failed_count = 0U;
        std::size_t cancelled_count = 0U;
        std::size_t output_count = 0U;
        std::uintmax_t declared_output_bytes = 0U;
        for (std::size_t index = 0U; index < document["items"].size(); ++index) {
            const auto& request = document["request"]["items"][index];
            const auto& saved = document["items"][index];
            if (!known_keys(request, {"work_id", "operation_id", "inputs", "options", "resource_keys"}) ||
                !request.contains("work_id") || !request["work_id"].is_string() ||
                !request.contains("operation_id") || !request["operation_id"].is_string() ||
                !request.contains("inputs") || !request["inputs"].is_array() || request["inputs"].size() != 1U ||
                !request.contains("options") || !request["options"].is_object() ||
                (request.contains("resource_keys") && (!request["resource_keys"].is_array() ||
                                                         !request["resource_keys"].empty())) ||
                !known_keys(saved, {"work_id", "operation_id", "input_references", "state", "attempts",
                    "error_code", "failure_summary", "retry_is_safe", "prior_outcomes", "outputs"}) ||
                !saved.contains("work_id") || !saved["work_id"].is_string() ||
                !saved.contains("operation_id") || !saved["operation_id"].is_string() ||
                !saved.contains("input_references") || !saved["input_references"].is_array() ||
                !saved.contains("state") || !saved["state"].is_string() ||
                !saved.contains("attempts") || !saved.contains("error_code") ||
                !saved.contains("failure_summary") || !saved["failure_summary"].is_string() ||
                !saved.contains("retry_is_safe") || !saved["retry_is_safe"].is_boolean() ||
                !saved.contains("prior_outcomes") || !saved["prior_outcomes"].is_array() ||
                !saved.contains("outputs") || !saved["outputs"].is_array()) {
                set_status_detail("A saved queue item is malformed or uses an unsupported adapter shape.");
                return;
            }
            const auto& input = request["inputs"][0];
            if (!known_keys(input, {"reference", "path"}) || !input.contains("reference") ||
                !input["reference"].is_string() || !input.contains("path") || !input["path"].is_string() ||
                request["work_id"] != saved["work_id"] || request["operation_id"] != saved["operation_id"] ||
                saved["input_references"].size() != 1U ||
                saved["input_references"][0] != input["reference"] ||
                !request["options"].is_object()) {
                set_status_detail("Saved request identities do not match the corresponding result items.");
                return;
            }
            QueueItem row;
            row.work_id = request["work_id"].get<std::string>();
            row.operation_id = request["operation_id"].get<std::string>();
            row.input_reference = input["reference"].get<std::string>();
            const auto folded_id = [](std::string value) {
                std::transform(value.begin(), value.end(), value.begin(), [](unsigned char character) {
                    return character >= 'A' && character <= 'Z'
                        ? static_cast<char>(character - 'A' + 'a') : static_cast<char>(character);
                });
                return value;
            };
            if (!valid_queue_identifier(row.work_id) ||
                std::any_of(restored_items.begin(), restored_items.end(), [&](const QueueItem& previous) {
                    return folded_id(previous.work_id) == folded_id(row.work_id);
                })) {
                set_status_detail("Saved work IDs must be bounded identifiers unique under filename rules.");
                return;
            }
            try {
                row.path = path_from_utf8(input["path"].get<std::string>());
            } catch (const std::exception&) {
                set_status_detail("A saved queue input path is not valid UTF-8.");
                return;
            }
            if (path_to_utf8(row.path).size() > kMaximumPathBytes || request["options"].size() > 64U) {
                set_status_detail("A saved queue path or option count exceeds the desktop limit.");
                return;
            }
            for (const auto& [key, value] : request["options"].items()) {
                if (!value.is_string() || key.empty() || key.size() > 64U || value.get<std::string>().size() > kMaximumOptionValueBytes) {
                    set_status_detail("A saved action option is invalid or exceeds the desktop limit.");
                    return;
                }
                row.options.emplace(key, value.get<std::string>());
            }
            BatchActionInvocation invocation;
            invocation.operation_id = row.operation_id;
            invocation.input_paths.push_back(row.path);
            invocation.options = row.options;
            if (!nudglet::batch_action_queue::registered_action_arguments(invocation)) {
                set_status_detail("A saved action is not in the current registered adapter catalog.");
                return;
            }

            BatchActionManifestItem item;
            item.work_id = row.work_id;
            item.operation_id = row.operation_id;
            item.input_references.push_back(row.input_reference);
            const auto& state = saved["state"].get_ref<const std::string&>();
            if (state == "queued") item.state = BatchActionItemState::queued;
            else if (state == "running") item.state = BatchActionItemState::running;
            else if (state == "succeeded") item.state = BatchActionItemState::succeeded;
            else if (state == "failed") item.state = BatchActionItemState::failed;
            else if (state == "cancelled") item.state = BatchActionItemState::cancelled;
            else {
                set_status_detail("A saved queue result has an unknown state.");
                return;
            }
            std::uintmax_t attempts{};
            if (!unsigned_value(saved["attempts"], attempts) || attempts > kBatchActionQueueMaximumAttempts) {
                set_status_detail("A saved queue result has an invalid attempt count.");
                return;
            }
            item.attempts = static_cast<std::size_t>(attempts);
            item.failure_summary = saved["failure_summary"].get<std::string>();
            if (item.failure_summary.size() > 1'024U) {
                set_status_detail("A saved failure summary exceeds the bounded manifest limit.");
                return;
            }
            item.retry_is_safe = saved["retry_is_safe"].get<bool>();
            if (saved["prior_outcomes"].size() > kBatchActionQueueMaximumAttempts) {
                set_status_detail("A saved item exceeds the prior-outcome history limit.");
                return;
            }
            for (const auto& prior : saved["prior_outcomes"]) {
                if (!known_keys(prior, {"state", "attempts", "error_code", "failure_summary"}) ||
                    !prior.contains("state") || !prior["state"].is_string() ||
                    !prior.contains("attempts") || !prior.contains("error_code") ||
                    !prior["error_code"].is_string() || !prior.contains("failure_summary") ||
                    !prior["failure_summary"].is_string()) {
                    set_status_detail("A saved prior outcome is malformed.");
                    return;
                }
                std::uintmax_t prior_attempts{};
                const auto prior_summary = prior["failure_summary"].get<std::string>();
                const auto prior_error = prior["error_code"].get<std::string>();
                const auto prior_state_text = prior["state"].get<std::string>();
                const auto prior_state = prior_state_text == "failed"
                    ? std::optional<BatchActionItemState>(BatchActionItemState::failed)
                    : prior_state_text == "cancelled"
                        ? std::optional<BatchActionItemState>(BatchActionItemState::cancelled)
                        : std::nullopt;
                std::optional<nudglet::OperationErrorCode> prior_code;
                if (prior_error == "invalid_input") prior_code = nudglet::OperationErrorCode::invalid_input;
                else if (prior_error == "not_found") prior_code = nudglet::OperationErrorCode::not_found;
                else if (prior_error == "permission_denied") prior_code = nudglet::OperationErrorCode::permission_denied;
                else if (prior_error == "io_error") prior_code = nudglet::OperationErrorCode::io_error;
                else if (prior_error == "cancelled") prior_code = nudglet::OperationErrorCode::cancelled;
                else if (prior_error == "unsupported") prior_code = nudglet::OperationErrorCode::unsupported;
                else if (prior_error == "internal_error") prior_code = nudglet::OperationErrorCode::internal_error;
                if (!unsigned_value(prior["attempts"], prior_attempts) ||
                    prior_attempts > kBatchActionQueueMaximumAttempts || !prior_code || !prior_state ||
                    !((*prior_state == BatchActionItemState::failed && prior_attempts > 0U &&
                        *prior_code != nudglet::OperationErrorCode::cancelled) ||
                      (*prior_state == BatchActionItemState::cancelled && prior_attempts == 0U &&
                        *prior_code == nudglet::OperationErrorCode::cancelled)) ||
                    prior_summary.size() > 1'024U) {
                    set_status_detail("A saved prior outcome exceeds its bounded values.");
                    return;
                }
                item.prior_outcomes.push_back({*prior_state,
                    static_cast<std::size_t>(prior_attempts), *prior_code, prior_summary});
            }
            if (!saved["error_code"].is_null()) {
                if (!saved["error_code"].is_string()) {
                    set_status_detail("A saved queue error code is malformed.");
                    return;
                }
                const auto code = saved["error_code"].get<std::string>();
                if (code == "invalid_input") item.error_code = nudglet::OperationErrorCode::invalid_input;
                else if (code == "not_found") item.error_code = nudglet::OperationErrorCode::not_found;
                else if (code == "permission_denied") item.error_code = nudglet::OperationErrorCode::permission_denied;
                else if (code == "io_error") item.error_code = nudglet::OperationErrorCode::io_error;
                else if (code == "cancelled") item.error_code = nudglet::OperationErrorCode::cancelled;
                else if (code == "unsupported") item.error_code = nudglet::OperationErrorCode::unsupported;
                else if (code == "internal_error") item.error_code = nudglet::OperationErrorCode::internal_error;
                else {
                    set_status_detail("A saved queue result has an unknown error code.");
                    return;
                }
            }
            if (saved["outputs"].size() > kBatchActionQueueMaximumOutputsPerItem) {
                set_status_detail("A saved queue item exceeds the bounded output count.");
                return;
            }
            for (const auto& output : saved["outputs"]) {
                if (!known_keys(output, {"path", "media_type", "size_bytes", "verified"}) ||
                    !output.contains("path") || !output["path"].is_string() ||
                    !output.contains("media_type") || !output["media_type"].is_string() ||
                    !output.contains("size_bytes") || !output.contains("verified") ||
                    !output["verified"].is_boolean()) {
                    set_status_detail("A saved output artifact is malformed.");
                    return;
                }
                std::uintmax_t size{};
                if (!unsigned_value(output["size_bytes"], size)) {
                    set_status_detail("A saved output artifact has an invalid byte count.");
                    return;
                }
                std::filesystem::path output_path;
                try {
                    output_path = path_from_utf8(output["path"].get<std::string>());
                } catch (const std::exception&) {
                    set_status_detail("A saved output path is not valid UTF-8.");
                    return;
                }
                item.outputs.push_back({std::move(output_path), output["media_type"].get<std::string>(),
                    size, output["verified"].get<bool>()});
            }
            if (item.state == BatchActionItemState::succeeded) {
                row.state = "succeeded";
                ++succeeded_count;
                if (item.outputs.size() > nudglet::diagnostics::kBatchActionQueueMaximumTotalOutputs - output_count) {
                    set_status_detail("Saved output counts exceed the queue manifest limit.");
                    return;
                }
                output_count += item.outputs.size();
                for (const auto& output : item.outputs) {
                    if (output.size_bytes > nudglet::diagnostics::kBatchActionQueueMaximumDeclaredOutputBytes -
                                                declared_output_bytes) {
                        set_status_detail("Saved output sizes exceed the queue manifest limit.");
                        return;
                    }
                    declared_output_bytes += output.size_bytes;
                }
            } else if (item.state == BatchActionItemState::failed) {
                row.state = "failed";
                ++failed_count;
            } else if (item.state == BatchActionItemState::cancelled) {
                row.state = "cancelled";
                ++cancelled_count;
            }
            row.attempts = item.attempts;
            restored_references.emplace_back(path_to_utf8(row.path), row.input_reference);
            restored_items.push_back(std::move(row));
            restored_manifest.items.push_back(std::move(item));
        }
        const auto aggregate_matches = [&](std::string_view key, std::uintmax_t expected) {
            std::uintmax_t actual{};
            return unsigned_value(document[std::string(key)], actual) && actual == expected;
        };
        if (!aggregate_matches("succeeded_count", succeeded_count) ||
            !aggregate_matches("failed_count", failed_count) ||
            !aggregate_matches("cancelled_count", cancelled_count) ||
            !aggregate_matches("output_count", output_count) ||
            !aggregate_matches("declared_output_bytes", declared_output_bytes)) {
            set_status_detail("Saved queue aggregate counts do not match the item outcomes.");
            return;
        }
        items_ = std::move(restored_items);
        input_references_ = std::move(restored_references);
        previous_manifest_ = std::move(restored_manifest);
        resume_manifest_path_ = *selected;
        next_work_id_ = items_.size() + 1U;
        next_reference_id_ = input_references_.size() + 1U;
        std::size_t suggested_attempt_limit = 1U;
        for (const auto& item : previous_manifest_->items) {
            if (item.retry_is_safe && item.attempts < nudglet::diagnostics::kBatchActionQueueMaximumAttempts)
                suggested_attempt_limit = std::max(suggested_attempt_limit, item.attempts + 1U);
        }
        const auto suggested_attempt_text = std::to_string(suggested_attempt_limit);
        attempts_input_->value(suggested_attempt_text.c_str());
        refresh_queue();
        set_status("Saved queue loaded. Successful and non-retryable outcomes will be retained.");
        set_status_detail("Choose a fresh result folder and output manifest. Only never-started or explicitly retry-safe items may run again.");
    }

    void choose_profile() {
        const auto selected = choose_path(Fl_Native_File_Chooser::BROWSE_FILE,
            "Choose a local PDF Submission Preflight profile", "JSON profile\t*.json");
        if (!selected) return;
        const auto utf8 = path_to_utf8(*selected);
        if (utf8.size() > kMaximumPathBytes) {
            set_status("The profile path exceeds the path limit.");
            return;
        }
        profile_input_->value(utf8.c_str());
    }

    void run_queue() {
        if (queue_running_) return;
        const auto manifest = serialize_queue();
        if (!manifest) {
            set_status_detail("Queue is empty or the bounded request manifest could not be serialized.");
            return;
        }
        const char* directory_text = output_directory_input_->value();
        const char* manifest_text = output_manifest_input_->value();
        if (directory_text == nullptr || directory_text[0] == '\0' ||
            manifest_text == nullptr || manifest_text[0] == '\0') {
            set_status_detail("Choose an existing output folder and a new result manifest path first.");
            return;
        }
        std::filesystem::path output_directory;
        std::filesystem::path output_manifest;
        try {
            output_directory = path_from_utf8(directory_text);
            output_manifest = path_from_utf8(manifest_text);
        } catch (const std::exception&) {
            set_status_detail("One of the selected output paths is not valid UTF-8.");
            return;
        }
        std::error_code directory_error;
        const auto directory_status = std::filesystem::symlink_status(output_directory, directory_error);
        if (directory_error || std::filesystem::is_symlink(directory_status) ||
            !std::filesystem::is_directory(directory_status)) {
            set_status_detail("The selected result folder must still exist and must not be a symbolic link.");
            return;
        }
        std::size_t concurrency{};
        std::size_t attempts{};
        std::size_t backoff{};
        if (!parse_integer(*concurrency_input_, 1U, 4U, concurrency) ||
            !parse_integer(*attempts_input_, 1U, 5U, attempts) ||
            !parse_integer(*backoff_input_, 0U, 10'000U, backoff)) {
            set_status_detail("Parallelism must be 1–4, attempts 1–5, and retry wait 0–10,000 ms.");
            return;
        }
        std::error_code output_error;
        const auto output_status = std::filesystem::symlink_status(output_manifest, output_error);
        if (output_error && output_error != std::errc::no_such_file_or_directory) {
            set_status_detail("The result manifest destination could not be inspected.");
            return;
        }
        if (!output_error && output_status.type() != std::filesystem::file_type::not_found) {
            set_status_detail("That result manifest already exists. Choose a new output path.");
            return;
        }
        const auto output_directory_utf8 = path_to_utf8(output_directory);
        const auto output_manifest_utf8 = path_to_utf8(output_manifest);
        if (output_directory_utf8.size() > kMaximumPathBytes || output_manifest_utf8.size() > kMaximumPathBytes) {
            set_status_detail("One of the selected output paths exceeds the path limit.");
            return;
        }

        std::error_code manifest_parent_error;
        const auto manifest_parent = output_manifest.parent_path().empty()
            ? std::filesystem::current_path(manifest_parent_error) : output_manifest.parent_path();
        if (manifest_parent_error || !std::filesystem::is_directory(manifest_parent, manifest_parent_error) ||
            manifest_parent_error) {
            set_status_detail("The result manifest's parent folder must already exist.");
            return;
        }
        const auto manifest_parent_status = std::filesystem::symlink_status(manifest_parent, manifest_parent_error);
        if (manifest_parent_error || std::filesystem::is_symlink(manifest_parent_status) ||
            !std::filesystem::is_directory(manifest_parent_status)) {
            set_status_detail("The result manifest's parent folder must be an ordinary directory.");
            return;
        }
        auto absolute_manifest = std::filesystem::absolute(output_manifest, manifest_parent_error).lexically_normal();
        if (manifest_parent_error) {
            set_status_detail("The result manifest path could not be normalized safely.");
            return;
        }
        std::vector<nudglet::diagnostics::BatchActionWorkItem> work_items;
        std::vector<std::filesystem::path> protected_inputs;
        work_items.reserve(items_.size());
        protected_inputs.reserve(items_.size());
        if (previous_manifest_.has_value()) {
            if (!selected_file_is_safe(resume_manifest_path_)) {
                set_status_detail("The selected saved queue manifest is missing or has become a symbolic link.");
                return;
            }
            protected_inputs.push_back(resume_manifest_path_);
        }
        for (const auto& queued_item : items_) {
            if (!selected_file_is_safe(queued_item.path)) {
                set_status_detail("A queued input is missing, no longer an ordinary file, or has become a symbolic link.");
                return;
            }
            if (const auto profile = queued_item.options.find("profile");
                profile != queued_item.options.end()) {
                try {
                    if (!selected_file_is_safe(path_from_utf8(profile->second))) {
                        set_status_detail("A queued PDF profile is missing or has become a symbolic link.");
                        return;
                    }
                } catch (const std::exception&) {
                    set_status_detail("A queued PDF profile path is no longer valid UTF-8.");
                    return;
                }
            }
            nudglet::diagnostics::BatchActionWorkItem item;
            item.work_id = queued_item.work_id;
            item.operation_id = queued_item.operation_id;
            item.inputs.push_back({queued_item.input_reference, queued_item.path});
            item.options = queued_item.options;
            work_items.push_back(std::move(item));
            protected_inputs.push_back(queued_item.path);
        }

        for (std::size_t index = 0; index < items_.size(); ++index) {
            const auto& queued_item = items_[index];
            std::error_code result_error;
            const auto result_path = output_directory / path_from_utf8(queued_item.work_id + ".json");
            const auto absolute_result = std::filesystem::absolute(result_path, result_error).lexically_normal();
            if (result_error) {
                set_status_detail("A result report path could not be normalized safely.");
                return;
            }
#if defined(_WIN32)
            auto manifest_key = path_to_utf8(absolute_manifest);
            auto result_key = path_to_utf8(absolute_result);
            std::transform(manifest_key.begin(), manifest_key.end(), manifest_key.begin(), [](unsigned char ch) {
                return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : static_cast<char>(ch);
            });
            std::transform(result_key.begin(), result_key.end(), result_key.begin(), [](unsigned char ch) {
                return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : static_cast<char>(ch);
            });
            const bool same_manifest = manifest_key == result_key;
#else
            const bool same_manifest = absolute_manifest == absolute_result;
#endif
            if (same_manifest) {
                set_status_detail("The result manifest path conflicts with a per-item result report.");
                return;
            }
            bool will_execute = true;
            if (previous_manifest_.has_value()) {
                const auto& saved = previous_manifest_->items[index];
                const bool never_started = saved.attempts == 0U &&
                    (saved.state == nudglet::diagnostics::BatchActionItemState::queued ||
                     saved.state == nudglet::diagnostics::BatchActionItemState::cancelled);
                const bool retry_safe_failure = saved.retry_is_safe &&
                    (saved.state == nudglet::diagnostics::BatchActionItemState::failed ||
                     saved.state == nudglet::diagnostics::BatchActionItemState::running);
                will_execute = (never_started || retry_safe_failure) && saved.attempts < attempts;
            }
            if (!will_execute) continue;
            std::error_code item_output_error;
            const auto item_output_status = std::filesystem::symlink_status(result_path, item_output_error);
            if (item_output_error && item_output_error != std::errc::no_such_file_or_directory) {
                set_status_detail("A per-item result destination could not be inspected.");
                return;
            }
            if (!item_output_error && item_output_status.type() != std::filesystem::file_type::not_found) {
                set_status_detail("A per-item result already exists. Choose a fresh output folder.");
                return;
            }
            for (const auto& input_path : protected_inputs) {
                std::error_code equivalent_error;
                if (std::filesystem::equivalent(input_path, result_path, equivalent_error)) {
                    set_status_detail("A result destination conflicts with a selected input file.");
                    return;
                }
                if (equivalent_error && equivalent_error != std::errc::no_such_file_or_directory) {
                    set_status_detail("The result destination could not be safely compared with selected inputs.");
                    return;
                }
            }
        }
        for (const auto& input_path : protected_inputs) {
            std::error_code equivalent_error;
            if (std::filesystem::equivalent(input_path, output_manifest, equivalent_error)) {
                set_status_detail("The manifest destination conflicts with a selected input file.");
                return;
            }
            if (equivalent_error && equivalent_error != std::errc::no_such_file_or_directory) {
                set_status_detail("The manifest path could not be safely compared with selected inputs.");
                return;
            }
        }

        auto executable_result = nudglet::platform::current_executable_path();
        if (std::holds_alternative<nudglet::OperationError>(executable_result)) {
            set_status_detail("The local executable could not be resolved.");
            return;
        }
        auto executable = std::get<std::filesystem::path>(std::move(executable_result)).parent_path();
#if defined(_WIN32)
        executable /= "nudglet.exe";
#else
        executable /= "nudglet";
#endif
        std::error_code executable_error;
        const auto executable_status = std::filesystem::symlink_status(executable, executable_error);
        if (executable_error || std::filesystem::is_symlink(executable_status) ||
            !std::filesystem::is_regular_file(executable_status)) {
            set_status_detail("The local Nudglet CLI executable was not found beside the desktop app.");
            return;
        }
        if (operation_activity_ && !operation_activity_(true)) {
            set_status_detail("Another local operation is already running.");
            return;
        }
        activity_reserved_ = static_cast<bool>(operation_activity_);
        if (queue_worker_.joinable()) queue_worker_.join();
        queue_cancellation_ = std::stop_source{};
        {
            std::lock_guard lock(progress_mutex_);
            pending_progress_.clear();
            pending_last_progress_.reset();
            queue_result_.reset();
        }
        nudglet::diagnostics::BatchActionQueueOptions queue_options;
        queue_options.maximum_concurrency = concurrency;
        queue_options.maximum_attempts = attempts;
        queue_options.retry_backoff = std::chrono::milliseconds(backoff);
        queue_running_ = true;
        for (auto& item : items_) {
            item.phase.clear();
            item.phase_step = 0U;
            item.detail.clear();
        }
        refresh_queue();
        progress_->value(0.0F);
        set_execution_controls(true);
        set_status(previous_manifest_.has_value() ? "Resuming saved local queue." : "Running local queue actions.");
        set_status_detail("Starting: 0 of " + std::to_string(work_items.size()) +
                          " complete; " + std::to_string(nudglet::batch_action_queue::kRegisteredActions.size()) +
                          " of " + std::to_string(nudglet::batch_action_queue::kRegisteredActions.size()) +
                          " registered action adapters are available.");
        update_queue_controls();
        const auto queue_token = queue_cancellation_.get_token();
        const auto previous_manifest = previous_manifest_;
        try {
            queue_worker_ = std::jthread([this, work_items = std::move(work_items),
                protected_inputs = std::move(protected_inputs), executable = std::move(executable),
                output_directory = std::move(output_directory), output_manifest = std::move(output_manifest),
                queue_options, queue_token, previous_manifest]() mutable {
                using QueueResult = nudglet::OperationResult<nudglet::diagnostics::BatchActionQueueReport>;
                QueueResult result = nudglet::OperationError{
                    nudglet::OperationErrorCode::internal_error, "The local queue did not complete."};
                try {
                    nudglet::diagnostics::BatchActionExecutor executor;
                    executor.maximum_safe_concurrency = 4U;
                    executor.execute = [&](const nudglet::diagnostics::BatchActionInvocation& invocation) {
                        if (invocation.report_phase) invocation.report_phase(kPhaseLaunching);
                        return execute_registered_action(invocation, executable, output_directory,
                                                          protected_inputs);
                    };
                    const auto progress = [this](const nudglet::diagnostics::BatchActionQueueProgress& event) {
                        std::lock_guard lock(progress_mutex_);
                        pending_last_progress_ = event;
                        if (!event.work_id.empty()) pending_progress_[event.work_id] = event;
                    };
                    result = previous_manifest
                        ? nudglet::diagnostics::resume_batch_action_queue(work_items, *previous_manifest,
                            executor, queue_options, progress, queue_token)
                        : nudglet::diagnostics::run_batch_action_queue(work_items, executor,
                            queue_options, progress, queue_token);
                    if (const auto* report = std::get_if<nudglet::diagnostics::BatchActionQueueReport>(&result)) {
                        const auto manifest_json = serialize_result_manifest(*report, work_items);
                        if (manifest_json.empty() ||
                            manifest_json.size() > nudglet::diagnostics::kBatchActionQueueMaximumOutputMetadataBytes ||
                            !write_new_file_exclusive(output_manifest, manifest_json)) {
                            result = nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                "The final result manifest could not be published without overwriting a file."};
                        } else {
                            const auto persisted = read_bounded_file(output_manifest,
                                nudglet::diagnostics::kBatchActionQueueMaximumOutputMetadataBytes);
                            const auto expected_json = nlohmann::json::parse(manifest_json, nullptr, false);
                            const auto actual_json = persisted
                                ? nlohmann::json::parse(*persisted, nullptr, false) : nlohmann::json{};
                            if (!persisted || expected_json.is_discarded() || actual_json != expected_json) {
                                result = nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                    "The result manifest did not pass read-back validation."};
                            }
                        }
                    }
                } catch (...) {
                    result = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "The local queue stopped after an internal exception."};
                }
                std::lock_guard lock(progress_mutex_);
                queue_result_ = std::move(result);
            });
        } catch (const std::exception&) {
            queue_running_ = false;
            if (activity_reserved_ && operation_activity_) (void)operation_activity_(false);
            activity_reserved_ = false;
            set_execution_controls(false);
            set_status("The local queue worker could not be started.");
            set_status_detail("No action was started.");
            return;
        }
        schedule_poll();
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->poll_queue();
    }

    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kProgressPollSeconds, poll_callback, this);
    }

    void poll_queue() {
        poll_scheduled_ = false;
        std::map<std::string, nudglet::diagnostics::BatchActionQueueProgress, std::less<>> updates;
        std::optional<nudglet::diagnostics::BatchActionQueueProgress> last_update;
        std::optional<nudglet::OperationResult<nudglet::diagnostics::BatchActionQueueReport>> completion;
        {
            std::lock_guard lock(progress_mutex_);
            updates.swap(pending_progress_);
            last_update = std::move(pending_last_progress_);
            pending_last_progress_.reset();
            if (queue_result_) {
                completion = std::move(queue_result_);
                queue_result_.reset();
            }
        }
        for (const auto& [work_id, event] : updates) {
            const auto item = std::find_if(items_.begin(), items_.end(), [&](const QueueItem& queued) {
                return queued.work_id == work_id;
            });
            if (item != items_.end())
                apply_progress(static_cast<std::size_t>(item - items_.begin()), event);
        }
        if (last_update) {
            const auto& event = *last_update;
            const auto percent = event.total_items == 0U ? 0U :
                event.completed_items * 100U / event.total_items;
            std::string detail = "Progress " + std::to_string(event.completed_items) + "/" +
                std::to_string(event.total_items) + " (" + std::to_string(percent) + "%) • " +
                std::to_string(event.running_items) + " running • " +
                std::to_string(event.succeeded_items) + " succeeded • " +
                std::to_string(event.failed_items) + " failed • " +
                std::to_string(event.cancelled_items) + " cancelled • adapters " +
                std::to_string(nudglet::batch_action_queue::kRegisteredActions.size()) + "/" +
                std::to_string(nudglet::batch_action_queue::kRegisteredActions.size());
            if (event.work_id.empty() && !event.message.empty())
                detail.append(" • ").append(event.message);
            set_status_detail(detail);
            progress_->value(static_cast<float>(std::clamp(event.fraction_complete, 0.0, 1.0) * 100.0));
        }
        if (completion) {
            if (queue_worker_.joinable()) queue_worker_.join();
            queue_running_ = false;
            if (activity_reserved_ && operation_activity_) (void)operation_activity_(false);
            activity_reserved_ = false;
            cancel_button_->deactivate();
            set_execution_controls(false);
            if (const auto* report = std::get_if<nudglet::diagnostics::BatchActionQueueReport>(&*completion)) {
                for (std::size_t index = 0U; index < items_.size() && index < report->manifest.items.size(); ++index) {
                    const auto& saved = report->manifest.items[index];
                    auto& row = items_[index];
                    row.state = std::string(nudglet::diagnostics::to_string(saved.state));
                    row.attempts = saved.attempts;
                    row.phase.clear();
                    row.phase_step = 0U;
                    row.detail.clear();
                    if (saved.error_code) {
                        row.detail = std::string(nudglet::to_string(*saved.error_code));
                        if (!saved.failure_summary.empty())
                            row.detail.append(": ").append(saved.failure_summary);
                    } else if (saved.state == nudglet::diagnostics::BatchActionItemState::succeeded) {
                        row.detail = "completed";
                    }
                }
                progress_->value(100.0F);
                refresh_queue();
                set_status("Queue finished: " + std::to_string(report->succeeded_count) + " succeeded, " +
                           std::to_string(report->failed_count) + " failed, " +
                           std::to_string(report->cancelled_count) + " cancelled.");
                const char* manifest_text = output_manifest_input_->value();
                const std::string manifest_path = manifest_text == nullptr ? std::string{} : manifest_text;
                set_status_detail("Coverage 100%: " + std::to_string(report->manifest.items.size()) +
                    " of " + std::to_string(report->manifest.items.size()) + " items reached a final state; " +
                    std::to_string(report->output_count) + " report(s), " +
                    std::to_string(report->declared_output_bytes) + " declared output bytes. Manifest: " +
                    safe_label(manifest_path));
            } else {
                const auto& error = std::get<nudglet::OperationError>(*completion);
                set_status("Queue stopped before the final manifest was published.");
                set_status_detail(error.message + " Per-item reports already published remain in the result folder.");
            }
            main_window_placeholder_redraw();
            return;
        }
        if (queue_running_) schedule_poll();
    }

    void cancel_queue() {
        if (!queue_running_) return;
        queue_cancellation_.request_stop();
        cancel_button_->deactivate();
        set_status("Cancellation requested.");
        set_status_detail("Running adapters receive cancellation immediately; queued items will be marked cancelled.");
    }

    void main_window_placeholder_redraw() {
        if (page_ != nullptr) page_->redraw();
    }

    void set_execution_controls(bool running) {
        if (running) {
            action_choice_->deactivate();
            choose_button_->deactivate();
            add_button_->deactivate();
            profile_input_->deactivate();
            profile_button_->deactivate();
            mime_input_->deactivate();
            layout_choice_->deactivate();
            source_choice_->deactivate();
            sample_format_choice_->deactivate();
            sample_rate_input_->deactivate();
            target_choice_->deactivate();
            output_directory_input_->deactivate();
            output_directory_button_->deactivate();
            output_manifest_input_->deactivate();
            output_manifest_button_->deactivate();
            resume_button_->deactivate();
            concurrency_input_->deactivate();
            attempts_input_->deactivate();
            backoff_input_->deactivate();
        } else {
            action_choice_->activate();
            choose_button_->activate();
            add_button_->activate();
            output_directory_input_->activate();
            output_directory_button_->activate();
            output_manifest_input_->activate();
            output_manifest_button_->activate();
            concurrency_input_->activate();
            attempts_input_->activate();
            backoff_input_->activate();
            update_action_options();
        }
        update_queue_controls();
    }

    void handle(Action action) {
        switch (action) {
        case Action::choose_inputs: choose_inputs(); break;
        case Action::add_inputs: add_inputs(); break;
        case Action::remove_item: remove_selected(); break;
        case Action::clear_queue: clear_queue(); break;
        case Action::choose_profile: choose_profile(); break;
        case Action::choose_output_directory: choose_directory(); break;
        case Action::choose_output_manifest: choose_output_manifest(); break;
        case Action::load_resume_manifest: load_resume_manifest(); break;
        case Action::run: run_queue(); break;
        case Action::cancel: cancel_queue(); break;
        }
    }

    Fl_Tabs* parent_tabs_{};
    OperationActivity operation_activity_;
    Fl_Group* page_{};
    Fl_Choice* action_choice_{};
    Fl_Input* profile_input_{};
    Fl_Button* profile_button_{};
    Fl_Input* mime_input_{};
    Fl_Box* mime_caption_{};
    Fl_Box* layout_caption_{};
    Fl_Box* source_caption_{};
    Fl_Box* format_caption_{};
    Fl_Box* sample_rate_caption_{};
    Fl_Box* target_caption_{};
    Fl_Choice* layout_choice_{};
    Fl_Choice* source_choice_{};
    Fl_Choice* sample_format_choice_{};
    Fl_Input* sample_rate_input_{};
    Fl_Choice* target_choice_{};
    Fl_Button* add_button_{};
    Fl_Button* choose_button_{};
    Fl_Button* remove_button_{};
    Fl_Button* clear_button_{};
    Fl_Box* status_{};
    Fl_Hold_Browser* queue_browser_{};
    Fl_Input* output_directory_input_{};
    Fl_Button* output_directory_button_{};
    Fl_Input* output_manifest_input_{};
    Fl_Button* output_manifest_button_{};
    Fl_Input* concurrency_input_{};
    Fl_Input* attempts_input_{};
    Fl_Input* backoff_input_{};
    Fl_Box* status_detail_{};
    Fl_Progress* progress_{};
    Fl_Button* run_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* resume_button_{};
    std::vector<QueueItem> items_;
    std::vector<std::filesystem::path> pending_paths_;
    std::vector<std::pair<std::string, std::string>> input_references_;
    std::optional<nudglet::diagnostics::BatchActionManifest> previous_manifest_;
    std::filesystem::path resume_manifest_path_;
    std::vector<CallbackContext*> contexts_;
    std::mutex progress_mutex_;
    std::map<std::string, nudglet::diagnostics::BatchActionQueueProgress, std::less<>> pending_progress_;
    std::optional<nudglet::diagnostics::BatchActionQueueProgress> pending_last_progress_;
    std::optional<nudglet::OperationResult<nudglet::diagnostics::BatchActionQueueReport>> queue_result_;
    std::jthread queue_worker_;
    std::stop_source queue_cancellation_;
    bool queue_running_{};
    bool poll_scheduled_{};
    bool activity_reserved_{};
    std::size_t next_work_id_{1U};
    std::size_t next_reference_id_{1U};
};

BatchActionQueueWorkspace::BatchActionQueueWorkspace(Fl_Tabs& parent_tabs,
                                                     OperationActivity operation_activity)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(operation_activity))) {}

BatchActionQueueWorkspace::~BatchActionQueueWorkspace() = default;

} // namespace nudglet::desktop
