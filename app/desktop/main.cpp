// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif
#include "main_ui.h"
#include "nudglet/diagnostics/universal_code_reader.h"

#include "audio_gap_inspector_workspace.h"
#include "audio_transcriber_workspace.h"
#include "authorized_watermark_cleanup_workspace.h"
#include "ai_provenance_inspector_workspace.h"
#include "alpha_edge_halo_repair_workspace.h"
#include "animated_image_integrity_workspace.h"
#include "archive_inspector_workspace.h"
#include "archive_safety_preflight_workspace.h"
#include "audio_video_sync_diagnoser_workspace.h"
#include "binary_hex_inspector_workspace.h"
#include "batch_action_queue_workspace.h"
#include "batch_link_extractor_workspace.h"
#include "broken_link_checker_workspace.h"
#include "build_log_root_cause_workspace.h"
#include "corrupt_media_triage_workspace.h"
#include "csv_repair_workspace.h"
#include "csv_locale_normalizer_workspace.h"
#include "jsonl_repair_workspace.h"
#include "citation_doi_auditor_workspace.h"
#include "email_thread_cleaner_workspace.h"
#include "jwt_inspector_workspace.h"
#include "pem_bundle_inspector_workspace.h"
#include "encoding_line_ending_doctor_workspace.h"
#include "openapi_contract_diff_workspace.h"
#include "terminology_auditor_workspace.h"
#include "text_secret_scrubber_workspace.h"
#include "structured_data_workbench_workspace.h"
#include "json_schema_workbench_workspace.h"
#include "cross_device_handoff_workspace.h"
#include "document_photo_rectifier_workspace.h"
#include "visual_difference_alignment_workspace.h"
#include "regex_workbench_workspace.h"
#include "visual_duplicate_clusterer_workspace.h"
#include "domain_homograph_inspector_workspace.h"
#include "dns_tls_diagnoser_workspace.h"
#include "http_response_diagnoser_workspace.h"
#include "image_color_profile_workspace.h"
#include "image_format_compatibility_workspace.h"
#include "image_metadata_privacy_auditor_workspace.h"
#include "image_print_size_workspace.h"
#include "local_network_drop_workspace.h"
#include "link_rescue_workspace.h"
#include "log_timeline_correlator_workspace.h"
#include "media_metadata_privacy_cleaner_workspace.h"
#include "nudglet/capabilities/capability_registry.h"
#include "nudglet/diagnostics/ffmpeg_image_encoder.h"
#include "nudglet/diagnostics/qr_barcode_payload_builder.h"
#include "nudglet/engines/engine_manager.h"
#include "nudglet/engines/engine_signature_trust_store.h"
#include "nudglet/engines/local_archive_engine_store.h"
#include "nudglet/platform/process.h"
#include "nudglet/platform/private_temporary_workspace.h"
#include "nudglet/platform/scroll_capture_provider.h"
#include "nudglet/platform/user_directories.h"
#include "engine_manager_workspace.h"
#include "pdf_structure_doctor_workspace.h"
#include "pdf_submission_preflight_workspace.h"
#include "pdf_target_size_optimizer_workspace.h"
#include "pdf_geometry_normalizer_workspace.h"
#include "pdf_redaction_verifier_workspace.h"
#include "true_pdf_redaction_workspace.h"
#include "pdf_font_glyph_auditor_workspace.h"
#include "pdf_form_annotation_integrity_doctor_workspace.h"
#include "searchable_pdf_maker_workspace.h"
#include "share_check_workspace.h"
#include "upload_doctor_workspace.h"
#include "configuration_file_doctor_workspace.h"
#include "command_palette_workspace.h"
#include "drive_preflight_workspace.h"
#include "email_attachment_extractor_workspace.h"
#include "email_authentication_workspace.h"
#include "exif_timestamp_corrector_workspace.h"
#include "file_identity_workspace.h"
#include "dependency_sbom_auditor_workspace.h"
#include "desktop_settings_workspace.h"
#include "git_patch_inspector_workspace.h"
#include "exact_duplicate_finder_workspace.h"
#include "file_folder_content_diff_workspace.h"
#include "filename_portability_workspace.h"
#include "folder_snapshot_workspace.h"
#include "har_privacy_sanitizer_workspace.h"
#include "har_timeline_explorer_workspace.h"
#include "ics_calendar_repair_workspace.h"
#include "loudness_clipping_auditor_workspace.h"
#include "media_compatibility_doctor_workspace.h"
#include "near_duplicate_document_finder_workspace.h"
#include "quick_capture_shelf_workspace.h"
#include "redirect_chain_auditor_workspace.h"
#include "release_artifact_preflight_workspace.h"
#include "sql_schema_migration_diff_workspace.h"
#include "screen_to_table_workspace.h"
#include "table_rescue_workspace.h"
#include "table_rescue_pdfium_provider.h"
#include "markdown_repair_workspace.h"
#include "markdown_asset_auditor_workspace.h"
#include "scan_batch_deskewer_workspace.h"
#include "scroll_capture_stitcher_workspace.h"
#include "stack_trace_organizer_workspace.h"
#include "secret_scanner_workspace.h"
#include "submission_package_validator_workspace.h"
#include "subtitle_repair_workspace.h"
#include "url_query_inspector_workspace.h"
#include "subtitle_sync_workspace.h"
#include "text_compare_workspace.h"
#include "text_diagnostics_workspace.h"
#include "verified_file_splitter_workspace.h"
#include "video_frame_contact_sheet_workspace.h"
#include "watermark_studio_workspace.h"
#include "vcf_contact_repair_workspace.h"
#include "workflow_composer_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_RGB_Image.H>
#include <FL/Fl_Scroll.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Display.H>
#include <FL/Fl_Widget.H>
#include <FL/Fl_Window.H>
#include <FL/fl_draw.H>
#include <FL/fl_ask.H>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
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
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using nudglet::capabilities::Capability;
using nudglet::capabilities::CapabilityCategory;
using nudglet::capabilities::CapabilityDescriptor;
using nudglet::capabilities::ImplementationState;

std::vector<const Capability*> visible_capabilities;
std::string selected_capability_id;

constexpr std::array<CapabilityCategory, 10U> categories{
    CapabilityCategory::screen_and_visual,
    CapabilityCategory::pdf_and_documents,
    CapabilityCategory::image_integrity,
    CapabilityCategory::text_and_writing,
    CapabilityCategory::structured_data,
    CapabilityCategory::project_diagnostics,
    CapabilityCategory::links_and_network,
    CapabilityCategory::files_and_archives,
    CapabilityCategory::media,
    CapabilityCategory::collaboration_and_workflows};

constexpr std::size_t kMaximumCodeReaderSelections = 256U;
constexpr std::size_t kMaximumCodeReaderPathBytes = 16U << 10U;
constexpr std::size_t kMaximumCodeReaderArgumentBytes = 64U << 10U;
constexpr std::size_t kCodeReaderPayloadPerCodeBytes = 64U << 10U;
constexpr std::size_t kCodeReaderPayloadTotalBytes = 256U << 10U;
constexpr std::size_t kCodeReaderMaximumTransferBytes = 8U << 20U;
constexpr std::size_t kCodeReaderMaximumClipboardBytes = 1U << 20U;

constexpr int kMinimumDashboardWidth = 1024;
constexpr int kMinimumDashboardHeight = 768;
// Height reserved for an Fl_Tabs tab strip. Fl_Tabs::tab_height() returns the
// gap between its own bounds and its children, so pages must be inset by this.
constexpr int kTabHeaderHeight = 24;

// Workspace pages are created at the full Fl_Tabs rectangle, which makes
// Fl_Tabs::tab_height() zero and hides the tab strip. Move each such page down
// by the tab header height while keeping its bottom edge. Only the page
// rectangle moves: Fl_Tabs clips the child area below the tab strip, so page
// contents keep their coordinates and are not drawn over the tabs.
void normalize_tab_page_geometry(Fl_Group* group) {
    if (group == nullptr) return;
    for (int index = 0; index < group->children(); ++index) {
        Fl_Widget* child = group->child(index);
        if (child == nullptr) continue;
        if (auto* tabs = dynamic_cast<Fl_Tabs*>(child)) {
            for (int page_index = 0; page_index < tabs->children(); ++page_index) {
                Fl_Widget* page = tabs->child(page_index);
                if (page == nullptr || page->y() >= tabs->y() + kTabHeaderHeight) continue;
                const int bottom = page->y() + page->h();
                const int top = tabs->y() + kTabHeaderHeight;
                if (bottom <= top) continue;
                page->Fl_Widget::resize(page->x(), top, page->w(), bottom - top);
                if (auto* page_group = page->as_group()) page_group->init_sizes();
            }
        }
        if (auto* child_group = child->as_group()) normalize_tab_page_geometry(child_group);
    }
}

class PrivateRequestManifest;
class CodeReaderRegionCanvas;

enum class ResultTarget { generic_command, code_reader, code_builder };

std::jthread operation_thread;
std::stop_source operation_cancellation;
Fl_Text_Buffer* command_result_buffer{};
Fl_Text_Buffer* code_reader_result_buffer{};

Fl_Text_Buffer* code_builder_result_buffer{};
Fl_Text_Buffer* code_builder_stderr_result_buffer{};
std::mutex command_result_mutex;
std::string pending_command_result;
std::string pending_command_stderr;
ResultTarget pending_result_target{ResultTarget::generic_command};
ResultTarget last_result_target{ResultTarget::generic_command};
int pending_command_exit_code{-1};
bool pending_command_stderr_truncated{};
bool command_result_pending{};
bool operation_active{};
bool application_closing{};
std::vector<std::string> selected_code_reader_files;
nlohmann::json code_reader_result_json;
bool code_reader_result_json_valid{};
std::shared_ptr<PrivateRequestManifest> selected_code_reader_capture;
std::string code_reader_temporary_capture_path;
std::unique_ptr<nudglet::platform::NativeScrollCaptureBackend> code_reader_capture_backend;
Fl_Window* code_reader_capture_prompt{};
Fl_Choice* code_reader_capture_display_choice{};
Fl_Window* code_reader_region_window{};
CodeReaderRegionCanvas* code_reader_region_canvas{};
std::vector<nudglet::platform::ScrollCaptureDisplay> code_reader_capture_displays;
std::vector<std::string> code_reader_capture_display_ids;
std::vector<Fl_Window*> code_reader_hidden_windows;
struct CodeReaderCaptureImage {
    std::uint32_t width{};
    std::uint32_t height{};
    std::vector<std::uint8_t> rgba;
};
std::shared_ptr<CodeReaderCaptureImage> code_reader_capture_image;
struct CodeReaderCaptureCompletion {
    std::shared_ptr<CodeReaderCaptureImage> image;
    std::optional<nudglet::OperationError> error;
};
std::mutex code_reader_capture_result_mutex;
std::optional<CodeReaderCaptureCompletion> code_reader_capture_completion;
struct CodeReaderEncodedCaptureCompletion {
    std::shared_ptr<PrivateRequestManifest> image_file;
    std::optional<nudglet::OperationError> error;
};
std::optional<CodeReaderEncodedCaptureCompletion> code_reader_encoded_capture_completion;
nlohmann::json code_builder_sheet_items = nlohmann::json::array();
std::size_t code_builder_sheet_manifest_bytes{};
std::size_t code_builder_sheet_input_bytes{};

class PrivateRequestManifest final {
public:
    PrivateRequestManifest(std::filesystem::path path,
                           std::shared_ptr<nudglet::platform::PrivateTemporaryWorkspace> workspace)
        : path_(std::move(path)), workspace_(std::move(workspace)) {}
    ~PrivateRequestManifest() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }

    PrivateRequestManifest(const PrivateRequestManifest&) = delete;
    PrivateRequestManifest& operator=(const PrivateRequestManifest&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
    std::shared_ptr<nudglet::platform::PrivateTemporaryWorkspace> workspace_;
};

[[nodiscard]] std::string fold_ascii(std::string_view value);

void set_code_builder_controls_active(bool active) {
    if (active) {
        code_builder_payload_type->activate();
        code_builder_correction->activate();
        if (code_builder_payload_type->value() == 0 || code_builder_payload_type->value() == 5)
            code_builder_symbology->activate();
        else code_builder_symbology->deactivate();
        code_builder_form_scroll->activate();
        code_builder_add_to_sheet_button->activate();
        code_builder_single_button->activate();
        if (code_builder_sheet_items.empty()) {
            code_builder_sheet_button->deactivate();
            code_builder_clear_sheet_button->deactivate();
        } else {
            code_builder_sheet_button->activate();
            code_builder_clear_sheet_button->activate();
        }
        code_builder_sheet_columns->activate();
        code_builder_sheet_rows->activate();
        code_builder_cancel_button->deactivate();
    } else {
        code_builder_payload_type->deactivate();
        code_builder_correction->deactivate();
        code_builder_symbology->deactivate();
        code_builder_form_scroll->deactivate();
        code_builder_add_to_sheet_button->deactivate();
        code_builder_clear_sheet_button->deactivate();
        code_builder_single_button->deactivate();
        code_builder_sheet_button->deactivate();
        code_builder_sheet_columns->deactivate();
        code_builder_sheet_rows->deactivate();
        code_builder_cancel_button->activate();
    }
}

void command_finished_on_ui(void*) {
    std::string result;
    std::string standard_error;
    ResultTarget target{};
    int exit_code = -1;
    bool standard_error_truncated = false;
    {
        std::lock_guard lock(command_result_mutex);
        if (!command_result_pending) return;
        result = std::move(pending_command_result);
        standard_error = std::move(pending_command_stderr);
        target = pending_result_target;
        exit_code = pending_command_exit_code;
        standard_error_truncated = pending_command_stderr_truncated;
        command_result_pending = false;
    }
    if (target == ResultTarget::code_reader) {
        code_reader_result_json_valid = false;
        code_reader_result_json = nlohmann::json{};
        const auto parsed = nlohmann::json::parse(result, nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object() && parsed.contains("files") &&
            parsed.at("files").is_array()) {
            code_reader_result_json = parsed;
            if (!code_reader_temporary_capture_path.empty()) {
                for (auto& file : code_reader_result_json["files"]) {
                    if (file.is_object() && file.contains("path") && file.at("path").is_string() &&
                        file.at("path").get_ref<const std::string&>() == code_reader_temporary_capture_path) {
                        file["path"] = "[captured screen region]";
                    }
                }
            }
            code_reader_result_json_valid = true;
            result = code_reader_result_json.dump(2) + "\n";
        }
        code_reader_temporary_capture_path.clear();
        code_reader_result_buffer->text(result.c_str());
        code_reader_scan_button->activate();
        code_reader_screen_capture_button->activate();
        code_reader_cancel_button->deactivate();
        if (code_reader_result_json_valid) {
            code_reader_copy_button->activate();
            code_reader_export_button->activate();
            const auto status = "Scan finished (CLI exit code " + std::to_string(exit_code) +
                "). Copy or export stays explicit; decoded contents are excluded by default.";
            code_reader_status->copy_label(status.c_str());
        } else {
            code_reader_copy_button->deactivate();
            code_reader_export_button->deactivate();
            code_reader_status->copy_label("The local scan did not return complete JSON results. Review the output below.");
        }
    } else if (target == ResultTarget::code_builder) {
        code_builder_result_buffer->text(result.c_str());
        code_builder_stderr_result_buffer->text(standard_error.c_str());
        set_code_builder_controls_active(true);
        std::string status;
        if (exit_code < 0) {
            status = "The local builder did not return an exit code. Review the JSON and standard error tabs.";
        } else {
            status = "CLI exit code " + std::to_string(exit_code) + ". JSON output and standard error are separate.";
        }
        if (standard_error_truncated) status.append(" Standard error was truncated.");
        code_builder_status->copy_label(status.c_str());
    } else {
        command_result_buffer->text(result.c_str());
        run_command_button->activate();
        cancel_command_button->deactivate();
        status_box->copy_label("Operation finished. Review the local result output.");
    }
    last_result_target = target;
    operation_active = false;
    main_window->redraw();
}

void publish_command_result(std::string result, ResultTarget target, std::string standard_error = {},
                            bool standard_error_truncated = false, int exit_code = -1) {
    {
        std::lock_guard lock(command_result_mutex);
        if (application_closing) return;
        pending_command_result = std::move(result);
        pending_command_stderr = std::move(standard_error);
        pending_result_target = target;
        pending_command_exit_code = exit_code;
        pending_command_stderr_truncated = standard_error_truncated;
        command_result_pending = true;
    }
    Fl::awake(command_finished_on_ui, nullptr);
}

void set_result_text(ResultTarget target, std::string_view result) {
    auto* buffer = target == ResultTarget::code_reader ? code_reader_result_buffer
        : (target == ResultTarget::code_builder ? code_builder_result_buffer : command_result_buffer);
    buffer->text(std::string(result).c_str());
    if (target == ResultTarget::code_reader) {
        code_reader_result_json_valid = false;
        code_reader_copy_button->deactivate();
        code_reader_export_button->deactivate();
        code_reader_scan_button->activate();
        code_reader_screen_capture_button->activate();
        code_reader_cancel_button->deactivate();
    } else if (target == ResultTarget::code_builder) {
        code_builder_stderr_result_buffer->text("");
    }
    last_result_target = target;
}

[[nodiscard]] std::string latest_dashboard_result() {
    constexpr std::size_t maximum_capture_bytes = 1U << 20U;
    constexpr std::string_view truncation_notice = "\n[Capture truncated to 1 MiB by the Quick Capture Shelf limit.]";
    if (operation_active) return {};
    Fl_Text_Buffer* buffer = last_result_target == ResultTarget::code_reader ? code_reader_result_buffer
        : (last_result_target == ResultTarget::code_builder ? code_builder_result_buffer : command_result_buffer);
    if (buffer == nullptr) return {};
    const int length = buffer->length();
    if (length <= 0) return {};
    std::unique_ptr<char, decltype(&std::free)> text(buffer->text(), &std::free);
    if (!text) return {};
    const bool truncated = static_cast<std::size_t>(length) > maximum_capture_bytes;
    const auto copied = truncated ? maximum_capture_bytes - truncation_notice.size()
                                  : static_cast<std::size_t>(length);
    std::string result(text.get(), copied);
    if (truncated) result.append(truncation_notice);
    return result;
}

void launch_cli_operation(std::vector<std::string> arguments, ResultTarget target,
                          std::shared_ptr<PrivateRequestManifest> request_manifest = {},
                          bool long_running = false) {
    if (operation_active) return;
    const auto desktop_executable = nudglet::platform::current_executable_path();
    if (const auto* error = std::get_if<nudglet::OperationError>(&desktop_executable)) {
        set_result_text(target, error->message);
        return;
    }
    const auto desktop_directory = std::get<std::filesystem::path>(desktop_executable).parent_path();
#if defined(_WIN32)
    const auto cli_executable = desktop_directory / "nudglet.exe";
#else
    const auto cli_executable = desktop_directory / "nudglet";
#endif
    std::error_code file_error;
    if (!std::filesystem::is_regular_file(cli_executable, file_error) || file_error) {
        set_result_text(target, "The Nudglet CLI executable was not found beside the desktop application.");
        return;
    }
    if (operation_thread.joinable()) operation_thread.join();
    operation_cancellation = std::stop_source{};
    const auto cancellation = operation_cancellation.get_token();
    operation_active = true;
    if (target == ResultTarget::code_reader) {
        code_reader_scan_button->deactivate();
        code_reader_screen_capture_button->deactivate();
        code_reader_copy_button->deactivate();
        code_reader_export_button->deactivate();
        code_reader_cancel_button->activate();
        code_reader_status->copy_label("Scanning the selected local files and screen region...");
        code_reader_result_buffer->text("Working...");
    } else if (target == ResultTarget::code_builder) {
        set_code_builder_controls_active(false);
        code_builder_status->copy_label("Generating locally and verifying each symbol...");
        code_builder_result_buffer->text("Working...");
        code_builder_stderr_result_buffer->text("");
    } else {
        run_command_button->deactivate();
        cancel_command_button->activate();
        status_box->copy_label("Running the selected local CLI operation...");
        command_result_buffer->text("Working...");
    }
    main_window->redraw();
    try {
        operation_thread = std::jthread([cli_executable, arguments = std::move(arguments), cancellation,
                                         target, long_running,
                                         request_manifest = std::move(request_manifest)]() mutable {
        (void)request_manifest;
        nudglet::platform::ProcessRunOptions options;
        if (target == ResultTarget::code_reader) {
            options.maximum_stdout_bytes = 8U << 20U;
            options.timeout = std::chrono::minutes{5};
        } else if (target == ResultTarget::code_builder) {
            options.capture_standard_error = true;
            options.maximum_stderr_bytes = 1U << 20U;
        } else if (long_running) {
            options.capture_standard_error = true;
            options.maximum_stderr_bytes = 4U << 20U;
            options.timeout = std::chrono::minutes{10};
        }
        const auto process_result = nudglet::platform::run_process(
            cli_executable, arguments, options, cancellation);
        if (const auto* error = std::get_if<nudglet::OperationError>(&process_result)) {
            publish_command_result("Operation could not complete: " + error->message, target);
            return;
        }
        const auto& result = std::get<nudglet::platform::ProcessRunResult>(process_result);
        std::string output = result.standard_output;
        if (target == ResultTarget::generic_command && long_running && !result.standard_error.empty()) {
            output.append("\n\nProgress and diagnostics:\n").append(result.standard_error);
            if (result.standard_error_truncated)
                output.append("\n[Progress and diagnostics were truncated at the local display limit.]\n");
        }
        if (target != ResultTarget::code_builder && target != ResultTarget::code_reader)
            output.append("\n\nExit code: ").append(std::to_string(result.exit_code));
        publish_command_result(std::move(output), target,
            target == ResultTarget::code_builder ? result.standard_error : std::string{},
            target == ResultTarget::code_builder && result.standard_error_truncated, result.exit_code);
        });
    } catch (const std::exception&) {
        operation_active = false;
        if (target == ResultTarget::code_reader) {
            code_reader_scan_button->activate();
            code_reader_cancel_button->deactivate();
            code_reader_status->copy_label("The local scan worker could not be started.");
        } else if (target == ResultTarget::code_builder) {
            set_code_builder_controls_active(true);
            code_builder_status->copy_label("The local builder worker could not be started.");
        } else {
            run_command_button->activate();
            cancel_command_button->deactivate();
            status_box->copy_label("The local operation worker could not be started.");
        }
        set_result_text(target, "The local operation could not be started.");
    }
}

void run_local_command(Fl_Widget*, void*) {
    if (operation_active) return;
    const char* input_text = command_arguments_input->value();
    const std::string_view raw_arguments = input_text == nullptr ? std::string_view{} : input_text;
    if (raw_arguments.size() > (64U << 10U)) {
        command_result_buffer->text("Arguments exceed the 64 KiB input limit.");
        return;
    }
    const auto arguments_json = nlohmann::json::parse(std::string(raw_arguments), nullptr, false);
    if (arguments_json.is_discarded() || !arguments_json.is_array() || arguments_json.empty() ||
        arguments_json.size() > 4096U) {
        command_result_buffer->text("Enter a non-empty JSON array of CLI arguments, such as [\"file\", \"identify\", \"report.pdf\", \"--json\"].");
        return;
    }
    std::vector<std::string> arguments;
    arguments.reserve(arguments_json.size());
    for (const auto& item : arguments_json) {
        if (!item.is_string() || item.get_ref<const std::string&>().size() > (1U << 20U)) {
            command_result_buffer->text("Every argument must be a string no longer than 1 MiB.");
            return;
        }
        arguments.push_back(item.get<std::string>());
    }
    launch_cli_operation(std::move(arguments), ResultTarget::generic_command);
}

[[nodiscard]] bool supported_code_reader_path(const std::filesystem::path& path) {
    const auto extension_utf8 = path.extension().u8string();
    const auto extension = fold_ascii(std::string(
        reinterpret_cast<const char*>(extension_utf8.data()), extension_utf8.size()));
    return extension == ".png" || extension == ".jpg" || extension == ".jpeg" ||
        extension == ".bmp" || extension == ".tif" || extension == ".tiff" || extension == ".webp" ||
        extension == ".pdf";
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
}

[[nodiscard]] std::shared_ptr<nudglet::platform::PrivateTemporaryWorkspace>
create_private_request_workspace() {
    auto root = nudglet::platform::ensure_user_application_directory(
        nudglet::platform::ApplicationDirectoryKind::cache);
    if (std::holds_alternative<nudglet::OperationError>(root)) return {};
    auto workspace = nudglet::platform::PrivateTemporaryWorkspace::create(
        std::get<std::filesystem::path>(std::move(root)));
    if (std::holds_alternative<nudglet::OperationError>(workspace)) return {};
    try {
        return std::make_shared<nudglet::platform::PrivateTemporaryWorkspace>(
            std::get<nudglet::platform::PrivateTemporaryWorkspace>(std::move(workspace)));
    } catch (const std::exception&) {
        return {};
    }
}

[[nodiscard]] bool write_private_workspace_file(const std::filesystem::path& path,
                                                 std::span<const std::byte> contents,
                                                 std::stop_token cancellation = {}) {
    if (contents.empty() || path.empty() || cancellation.stop_requested()) return false;
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_WRITE_THROUGH |
                                  FILE_FLAG_OPEN_REPARSE_POINT,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    bool succeeded = true;
    std::size_t offset = 0U;
    while (offset < contents.size() && !cancellation.stop_requested()) {
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(contents.size() - offset, 1U << 20U));
        DWORD written = 0U;
        if (WriteFile(file, contents.data() + offset, amount, &written, nullptr) == 0 || written != amount) {
            succeeded = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (cancellation.stop_requested()) succeeded = false;
    if (succeeded && FlushFileBuffers(file) == 0) succeeded = false;
    if (CloseHandle(file) == 0) succeeded = false;
    if (!succeeded) (void)DeleteFileW(path.c_str());
    return succeeded;
#else
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                            S_IRUSR | S_IWUSR);
    if (file < 0) return false;
    bool succeeded = true;
    std::size_t offset = 0U;
    while (offset < contents.size() && !cancellation.stop_requested()) {
        const auto written = ::write(file, contents.data() + offset, contents.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            succeeded = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (cancellation.stop_requested()) succeeded = false;
    if (succeeded && ::fsync(file) != 0) succeeded = false;
    if (::close(file) != 0) succeeded = false;
    if (!succeeded) (void)::unlink(path.c_str());
    return succeeded;
#endif
}

[[nodiscard]] std::shared_ptr<PrivateRequestManifest>
create_private_request_manifest(std::string_view contents,
                                std::size_t maximum_manifest_bytes = 1U << 20U) {
    if (contents.empty() || contents.size() > maximum_manifest_bytes ||
        maximum_manifest_bytes > (32U << 20U)) return {};
    auto workspace = create_private_request_workspace();
    if (!workspace) return {};
    auto path_result = workspace->allocate_file_path(nudglet::platform::TemporaryArtifactKind::json);
    if (std::holds_alternative<nudglet::OperationError>(path_result)) return {};
    const auto path = std::get<std::filesystem::path>(std::move(path_result));
    const auto bytes = std::span<const std::byte>(reinterpret_cast<const std::byte*>(contents.data()),
                                                  contents.size());
    if (!write_private_workspace_file(path, bytes)) return {};
    try {
        return std::make_shared<PrivateRequestManifest>(path, std::move(workspace));
    } catch (const std::exception&) {
        return {};
    }
}

[[nodiscard]] std::shared_ptr<PrivateRequestManifest>
create_private_code_reader_image(std::span<const std::uint8_t> contents, std::stop_token cancellation) {
    if (contents.empty() || contents.size() > nudglet::diagnostics::kRasterImageEncoderMaximumOutputBytes ||
        cancellation.stop_requested()) return {};
    auto workspace = create_private_request_workspace();
    if (!workspace) return {};
    auto path_result = workspace->allocate_file_path(nudglet::platform::TemporaryArtifactKind::png);
    if (std::holds_alternative<nudglet::OperationError>(path_result)) return {};
    const auto path = std::get<std::filesystem::path>(std::move(path_result));
    const auto bytes = std::span<const std::byte>(reinterpret_cast<const std::byte*>(contents.data()),
                                                  contents.size());
    if (!write_private_workspace_file(path, bytes, cancellation)) return {};
    try {
        return std::make_shared<PrivateRequestManifest>(path, std::move(workspace));
    } catch (const std::exception&) {
        return {};
    }
}

struct CodeReaderRegionRect {
    std::uint32_t x{};
    std::uint32_t y{};
    std::uint32_t width{};
    std::uint32_t height{};
};

class CodeReaderRegionCanvas final : public Fl_Widget {
public:
    CodeReaderRegionCanvas(int x, int y, int width, int height)
        : Fl_Widget(x, y, width, height) {
        box(FL_DOWN_BOX);
    }

    void set_image(std::shared_ptr<CodeReaderCaptureImage> image) {
        image_ = std::move(image);
        rgb_image_.reset();
        region_ = {};
        dragging_ = false;
        if (image_ && image_->width > 0U && image_->height > 0U && !image_->rgba.empty()) {
            rgb_image_ = std::make_unique<Fl_RGB_Image>(image_->rgba.data(),
                static_cast<int>(image_->width), static_cast<int>(image_->height), 4,
                static_cast<int>(static_cast<std::size_t>(image_->width) * 4U));
            region_ = {0U, 0U, image_->width, image_->height};
        }
        redraw();
    }

    [[nodiscard]] CodeReaderRegionRect selected_region() const noexcept { return region_; }

    int handle(int event) override {
        if (image_ == nullptr || rgb_image_ == nullptr) return Fl_Widget::handle(event);
        const auto bounds = image_bounds();
        switch (event) {
        case FL_PUSH:
            if (Fl::event_button() != FL_LEFT_MOUSE || Fl::event_x() < bounds[0] ||
                Fl::event_y() < bounds[1] || Fl::event_x() >= bounds[0] + bounds[2] ||
                Fl::event_y() >= bounds[1] + bounds[3]) return 0;
            dragging_ = true;
            drag_start_ = image_point(Fl::event_x(), Fl::event_y(), bounds);
            region_ = {drag_start_.first, drag_start_.second, 1U, 1U};
            redraw();
            return 1;
        case FL_DRAG:
            if (!dragging_) return 0;
            update_drag(Fl::event_x(), Fl::event_y(), bounds);
            return 1;
        case FL_RELEASE:
            if (!dragging_) return 0;
            update_drag(Fl::event_x(), Fl::event_y(), bounds);
            dragging_ = false;
            return 1;
        default:
            return Fl_Widget::handle(event);
        }
    }

    void draw() override {
        draw_box();
        if (image_ == nullptr || rgb_image_ == nullptr) return;
        const auto bounds = image_bounds();
        rgb_image_->draw(bounds[0], bounds[1], bounds[2], bounds[3]);
        if (region_.width == 0U || region_.height == 0U) return;
        const double scale_x = static_cast<double>(bounds[2]) / image_->width;
        const double scale_y = static_cast<double>(bounds[3]) / image_->height;
        const int left = bounds[0] + static_cast<int>(region_.x * scale_x);
        const int top = bounds[1] + static_cast<int>(region_.y * scale_y);
        const int right = bounds[0] + static_cast<int>((region_.x + region_.width) * scale_x);
        const int bottom = bounds[1] + static_cast<int>((region_.y + region_.height) * scale_y);
        fl_color(FL_YELLOW);
        fl_line_style(FL_SOLID, 2);
        fl_rect(left, top, std::max(1, right - left), std::max(1, bottom - top));
        fl_line_style(0);
    }

private:
    [[nodiscard]] std::array<int, 4> image_bounds() const noexcept {
        if (image_ == nullptr || image_->width == 0U || image_->height == 0U) return {x() + 8, y() + 8, 1, 1};
        const int inner_x = x() + 8;
        const int inner_y = y() + 8;
        const int inner_width = std::max(1, w() - 16);
        const int inner_height = std::max(1, h() - 16);
        const double scale = std::min(static_cast<double>(inner_width) / image_->width,
                                      static_cast<double>(inner_height) / image_->height);
        const int display_width = std::max(1, static_cast<int>(image_->width * scale));
        const int display_height = std::max(1, static_cast<int>(image_->height * scale));
        return {inner_x + (inner_width - display_width) / 2,
                inner_y + (inner_height - display_height) / 2, display_width, display_height};
    }

    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t>
    image_point(int event_x, int event_y, const std::array<int, 4>& bounds) const noexcept {
        const double image_x = static_cast<double>(event_x - bounds[0]) * image_->width / bounds[2];
        const double image_y = static_cast<double>(event_y - bounds[1]) * image_->height / bounds[3];
        return {std::min(image_->width - 1U, static_cast<std::uint32_t>(std::max(0.0, image_x))),
                std::min(image_->height - 1U, static_cast<std::uint32_t>(std::max(0.0, image_y)))};
    }

    void update_drag(int event_x, int event_y, const std::array<int, 4>& bounds) {
        const auto point = image_point(std::clamp(event_x, bounds[0], bounds[0] + bounds[2] - 1),
                                       std::clamp(event_y, bounds[1], bounds[1] + bounds[3] - 1), bounds);
        const auto left = std::min(drag_start_.first, point.first);
        const auto top = std::min(drag_start_.second, point.second);
        region_ = {left, top, std::max(drag_start_.first, point.first) - left + 1U,
                   std::max(drag_start_.second, point.second) - top + 1U};
        redraw();
    }

    std::shared_ptr<CodeReaderCaptureImage> image_;
    std::unique_ptr<Fl_RGB_Image> rgb_image_;
    CodeReaderRegionRect region_{};
    std::pair<std::uint32_t, std::uint32_t> drag_start_{};
    bool dragging_{};
};

void restore_code_reader_capture_windows() {
    for (auto* hidden : code_reader_hidden_windows) {
        if (hidden != nullptr && !application_closing) hidden->show();
    }
    code_reader_hidden_windows.clear();
    Fl::flush();
}

void hide_code_reader_capture_windows() {
    code_reader_hidden_windows.clear();
    for (Fl_Window* current = Fl::first_window(); current != nullptr; current = Fl::next_window(current)) {
        if (current->visible()) {
            code_reader_hidden_windows.push_back(current);
            current->hide();
        }
    }
    Fl::flush();
}

void code_reader_capture_finished_on_ui(void*);
void code_reader_capture_encoded_on_ui(void*);
void begin_code_reader_screen_capture(void* data);
void choose_code_reader_capture_region(bool full_screen);
void cancel_code_reader_capture_prompt(Fl_Widget*, void*);
void refresh_code_reader_selection();
void scan_code_reader_images(Fl_Widget*, void*);

void clear_code_reader_transfer_results() {
    code_reader_result_json = nlohmann::json{};
    code_reader_result_json_valid = false;
    code_reader_result_buffer->text("");
    code_reader_copy_button->deactivate();
    code_reader_export_button->deactivate();
    code_reader_include_export_payload->value(0);
}

void start_code_reader_capture_prompt(Fl_Widget*, void*) {
    if (operation_active || application_closing) return;
    if (!code_reader_capture_backend) {
        code_reader_capture_backend = nudglet::platform::make_native_scroll_capture_backend();
    }
    if (!code_reader_capture_backend) {
        code_reader_status->copy_label("Native screen capture is unavailable. Save a screenshot with your system capture tool and choose the local image.");
        return;
    }
    auto displays_result = code_reader_capture_backend->list_displays();
    if (const auto* error = std::get_if<nudglet::OperationError>(&displays_result)) {
        code_reader_status->copy_label(error->message.c_str());
        return;
    }
    code_reader_capture_displays = std::get<std::vector<nudglet::platform::ScrollCaptureDisplay>>(
        std::move(displays_result));
    if (code_reader_capture_displays.empty()) {
        code_reader_status->copy_label("No local display is available for capture.");
        return;
    }
    clear_code_reader_transfer_results();
    if (code_reader_capture_prompt == nullptr) {
        code_reader_capture_prompt = new Fl_Window(500, 198, "Capture a screen region");
        code_reader_capture_prompt->begin();
        auto* instructions = new Fl_Box(18, 14, 464, 48,
            "Choose one local display. The screen is captured only after you continue; notifications and other visible content may be included.");
        instructions->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        instructions->labelsize(12);
        code_reader_capture_display_choice = new Fl_Choice(18, 82, 464, 30, "Display");
        code_reader_capture_display_choice->align(FL_ALIGN_TOP_LEFT);
        auto* capture = new Fl_Button(18, 142, 190, 34, "Capture screen…");
        auto* cancel = new Fl_Button(222, 142, 150, 34, "Cancel");
        capture->callback([](Fl_Widget*, void*) {
            if (code_reader_capture_display_choice == nullptr || code_reader_capture_prompt == nullptr) return;
            const int selected = code_reader_capture_display_choice->value();
            if (selected < 0 || static_cast<std::size_t>(selected) >= code_reader_capture_display_ids.size()) return;
            auto* display_id = new std::string(code_reader_capture_display_ids[static_cast<std::size_t>(selected)]);
            code_reader_capture_prompt->hide();
            operation_cancellation = std::stop_source{};
            operation_active = true;
            code_reader_screen_capture_button->deactivate();
            code_reader_scan_button->deactivate();
            code_reader_cancel_button->activate();
            code_reader_status->copy_label("Hiding Nudglet before local screen capture…");
            hide_code_reader_capture_windows();
            Fl::add_timeout(0.16, begin_code_reader_screen_capture, display_id);
        }, nullptr);
        cancel->callback(cancel_code_reader_capture_prompt);
        code_reader_capture_prompt->callback(cancel_code_reader_capture_prompt);
        code_reader_capture_prompt->set_non_modal();
        code_reader_capture_prompt->end();
    }
    code_reader_capture_display_choice->clear();
    code_reader_capture_display_ids.clear();
    int selected_index = 0;
    for (std::size_t index = 0U; index < code_reader_capture_displays.size(); ++index) {
        const auto& display = code_reader_capture_displays[index];
        const auto label = display.name + " — " + std::to_string(display.width) + " × " +
            std::to_string(display.height) + " px" + (display.primary ? " (primary)" : "");
        code_reader_capture_display_choice->add(label.c_str());
        code_reader_capture_display_ids.push_back(display.id);
        if (display.primary) selected_index = static_cast<int>(index);
    }
    code_reader_capture_display_choice->value(selected_index);
    code_reader_capture_prompt->show();
    code_reader_capture_prompt->take_focus();
    code_reader_status->copy_label("Select a local display, then explicitly choose Capture screen.");
}

void cancel_code_reader_capture_prompt(Fl_Widget*, void*) {
    if (code_reader_capture_prompt != nullptr) code_reader_capture_prompt->hide();
    code_reader_status->copy_label("Screen capture cancelled. No screenshot was taken.");
}

void begin_code_reader_screen_capture(void* data) {
    std::unique_ptr<std::string> display_id(static_cast<std::string*>(data));
    if (display_id == nullptr || !code_reader_capture_backend || application_closing) {
        restore_code_reader_capture_windows();
        operation_active = false;
        code_reader_cancel_button->deactivate();
        refresh_code_reader_selection();
        return;
    }
    if (operation_cancellation.stop_requested()) {
        restore_code_reader_capture_windows();
        operation_active = false;
        code_reader_cancel_button->deactivate();
        refresh_code_reader_selection();
        code_reader_status->copy_label("Screen capture cancelled before the operating system read pixels.");
        return;
    }
    if (operation_thread.joinable()) operation_thread.join();
    const auto cancellation = operation_cancellation.get_token();
    try {
        operation_thread = std::jthread([selected_display = std::move(*display_id), cancellation](std::stop_token thread_stop) {
            CodeReaderCaptureCompletion completion;
            const auto cancelled = [&] { return cancellation.stop_requested() || thread_stop.stop_requested(); };
            try {
            if (cancelled()) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                    "Screen capture was cancelled before the operating system read pixels."};
            } else if (!code_reader_capture_backend) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::unsupported,
                    "Native screen capture is unavailable on this platform."};
            } else {
                auto capture_result = code_reader_capture_backend->capture_display(selected_display, cancellation);
                if (const auto* error = std::get_if<nudglet::OperationError>(&capture_result)) {
                    completion.error = *error;
                } else {
                    auto frame = std::get<nudglet::diagnostics::OwnedScrollCaptureFrame>(std::move(capture_result));
                    constexpr std::size_t bytes_per_pixel = 4U;
                    const auto maximum_pixels = nudglet::diagnostics::kScrollStitcherMaximumFramePixels;
                    const auto maximum_dimension = nudglet::diagnostics::kScrollStitcherMaximumFrameDimension;
                    if (frame.width == 0U || frame.height == 0U || frame.width > maximum_dimension ||
                        frame.height > maximum_dimension || static_cast<std::uint64_t>(frame.width) * frame.height > maximum_pixels ||
                        frame.pixel_format != nudglet::diagnostics::ScrollCapturePixelFormat::rgba32 ||
                        frame.width > std::numeric_limits<std::size_t>::max() / bytes_per_pixel ||
                        frame.row_stride != static_cast<std::size_t>(frame.width) * bytes_per_pixel ||
                        frame.height > std::numeric_limits<std::size_t>::max() / frame.row_stride ||
                        frame.pixels.size() != frame.row_stride * static_cast<std::size_t>(frame.height)) {
                        completion.error = nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                            "The operating system returned a screen image outside the bounded RGBA capture limits."};
                    } else if (cancelled()) {
                        completion.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                            "Screen capture was cancelled after the operating system read pixels."};
                    } else {
                        completion.image = std::make_shared<CodeReaderCaptureImage>();
                        completion.image->width = frame.width;
                        completion.image->height = frame.height;
                        completion.image->rgba = std::move(frame.pixels);
                    }
                }
            }
            } catch (const std::exception&) {
                completion.image.reset();
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "The bounded screen capture could not be prepared in memory."};
            }
            {
                std::lock_guard lock(code_reader_capture_result_mutex);
                code_reader_capture_completion = std::move(completion);
            }
            Fl::awake(code_reader_capture_finished_on_ui, nullptr);
        });
    } catch (const std::exception&) {
        restore_code_reader_capture_windows();
        operation_active = false;
        code_reader_cancel_button->deactivate();
        refresh_code_reader_selection();
        code_reader_status->copy_label("The local screen capture worker could not be started.");
    }
}

void show_code_reader_region_dialog(const std::shared_ptr<CodeReaderCaptureImage>& image) {
    if (image == nullptr || image->rgba.empty() || application_closing) return;
    if (code_reader_region_window == nullptr) {
        code_reader_region_window = new Fl_Window(1000, 760, "Choose the code region");
        code_reader_region_window->begin();
        auto* guidance = new Fl_Box(20, 14, 960, 26,
            "Drag over the captured screen to choose a region. Captured pixels remain local and are removed after this scan.");
        guidance->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        code_reader_region_canvas = new CodeReaderRegionCanvas(20, 48, 960, 620);
        auto* full = new Fl_Button(20, 692, 190, 38, "Scan full display");
        auto* selected = new Fl_Button(224, 692, 220, 38, "Scan selected region");
        auto* cancel = new Fl_Button(458, 692, 150, 38, "Cancel");
        full->callback([](Fl_Widget*, void*) { choose_code_reader_capture_region(true); }, nullptr);
        selected->callback([](Fl_Widget*, void*) { choose_code_reader_capture_region(false); }, nullptr);
        cancel->callback([](Fl_Widget*, void*) {
            if (code_reader_region_window != nullptr) code_reader_region_window->hide();
            code_reader_capture_image.reset();
            code_reader_status->copy_label("Screen image selection cancelled. No scan was started.");
        }, nullptr);
        code_reader_region_window->callback([](Fl_Widget*, void*) {
            if (code_reader_region_window != nullptr) code_reader_region_window->hide();
            code_reader_capture_image.reset();
            code_reader_status->copy_label("Screen image selection cancelled. No scan was started.");
        });
        code_reader_region_window->set_modal();
        code_reader_region_window->end();
    }
    code_reader_capture_image = image;
    code_reader_region_canvas->set_image(image);
    code_reader_region_window->show();
    code_reader_region_window->take_focus();
}

void code_reader_capture_finished_on_ui(void*) {
    CodeReaderCaptureCompletion completion;
    {
        std::lock_guard lock(code_reader_capture_result_mutex);
        if (!code_reader_capture_completion) return;
        completion = std::move(*code_reader_capture_completion);
        code_reader_capture_completion.reset();
    }
    restore_code_reader_capture_windows();
    operation_active = false;
    code_reader_cancel_button->deactivate();
    refresh_code_reader_selection();
    if (application_closing) return;
    if (completion.error) {
        code_reader_status->copy_label(completion.error->message.c_str());
        return;
    }
    if (!completion.image) {
        code_reader_status->copy_label("The screen capture ended without an image.");
        return;
    }
    code_reader_status->copy_label("Screen captured locally. Choose the full display or drag a region to scan.");
    show_code_reader_region_dialog(completion.image);
}

void choose_code_reader_capture_region(bool full_screen) {
    if (operation_active || code_reader_capture_image == nullptr || code_reader_region_canvas == nullptr) return;
    const auto image = code_reader_capture_image;
    auto region = full_screen ? CodeReaderRegionRect{0U, 0U, image->width, image->height}
                              : code_reader_region_canvas->selected_region();
    if (region.width == 0U || region.height == 0U || region.x >= image->width || region.y >= image->height ||
        region.width > image->width - region.x || region.height > image->height - region.y) {
        code_reader_status->copy_label("Drag over a non-empty region within the captured display.");
        return;
    }
    if (selected_code_reader_files.size() >= kMaximumCodeReaderSelections) {
        code_reader_status->copy_label("Remove one selected file before adding a screen capture to the 256-input batch.");
        return;
    }
    if (code_reader_region_window != nullptr) code_reader_region_window->hide();
    code_reader_capture_image.reset();
    operation_cancellation = std::stop_source{};
    const auto cancellation = operation_cancellation.get_token();
    operation_active = true;
    code_reader_screen_capture_button->deactivate();
    code_reader_scan_button->deactivate();
    code_reader_cancel_button->activate();
    code_reader_status->copy_label("Preparing a private, temporary PNG for the selected screen region…");
    if (operation_thread.joinable()) operation_thread.join();
    try {
        operation_thread = std::jthread([image, region, cancellation](std::stop_token thread_stop) {
            CodeReaderEncodedCaptureCompletion completion;
            const auto cancelled = [&] { return cancellation.stop_requested() || thread_stop.stop_requested(); };
            try {
            const auto pixel_count = static_cast<std::uint64_t>(region.width) * region.height;
            if (cancelled()) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                    "Screen region preparation was cancelled before writing a temporary image."};
            } else if (pixel_count == 0U || pixel_count > nudglet::diagnostics::kUniversalCodeReaderMaximumPixels ||
                       region.width > nudglet::diagnostics::kUniversalCodeReaderMaximumDimension ||
                       region.height > nudglet::diagnostics::kUniversalCodeReaderMaximumDimension ||
                       image->width > std::numeric_limits<std::size_t>::max() / 4U ||
                       image->rgba.size() != static_cast<std::size_t>(image->width) * image->height * 4U) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                    "The selected screen region exceeds the bounded code reader image limits."};
            } else {
                std::vector<std::uint8_t> cropped(static_cast<std::size_t>(pixel_count) * 4U);
                const auto source_stride = static_cast<std::size_t>(image->width) * 4U;
                const auto target_stride = static_cast<std::size_t>(region.width) * 4U;
                bool copy_ok = true;
                for (std::uint32_t row = 0U; row < region.height; ++row) {
                    if (cancelled()) { copy_ok = false; break; }
                    const auto source_offset = static_cast<std::size_t>(region.y + row) * source_stride +
                        static_cast<std::size_t>(region.x) * 4U;
                    std::memcpy(cropped.data() + static_cast<std::size_t>(row) * target_stride,
                                image->rgba.data() + source_offset, target_stride);
                }
                if (!copy_ok) {
                    completion.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                        "Screen region preparation was cancelled while cropping pixels."};
                } else {
                    const nudglet::diagnostics::RgbaRasterView raster{
                        region.width, region.height, target_stride,
                        std::span<const std::uint8_t>(cropped.data(), cropped.size())};
                    auto encoded = nudglet::diagnostics::encode_raster_png(
                        raster, nudglet::diagnostics::kRasterImageEncoderMaximumOutputBytes, cancellation);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&encoded)) {
                        completion.error = *error;
                    } else if (cancelled()) {
                        completion.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                            "Screen region preparation was cancelled before a temporary image was written."};
                    } else {
                        const auto& bytes = std::get<std::vector<std::uint8_t>>(encoded);
                        completion.image_file = create_private_code_reader_image(
                            std::span<const std::uint8_t>(bytes.data(), bytes.size()), cancellation);
                        if (!completion.image_file) {
                            completion.error = nudglet::OperationError{cancelled()
                                ? nudglet::OperationErrorCode::cancelled : nudglet::OperationErrorCode::io_error,
                                "A private temporary screen image could not be created."};
                        }
                    }
                }
            }
            } catch (const std::exception&) {
                completion.image_file.reset();
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "The bounded screen region could not be encoded."};
            }
            {
                std::lock_guard lock(code_reader_capture_result_mutex);
                code_reader_encoded_capture_completion = std::move(completion);
            }
            Fl::awake(code_reader_capture_encoded_on_ui, nullptr);
        });
    } catch (const std::exception&) {
        operation_active = false;
        code_reader_cancel_button->deactivate();
        code_reader_screen_capture_button->activate();
        code_reader_status->copy_label("The screen image preparation worker could not be started.");
    }
}

void code_reader_capture_encoded_on_ui(void*) {
    CodeReaderEncodedCaptureCompletion completion;
    {
        std::lock_guard lock(code_reader_capture_result_mutex);
        if (!code_reader_encoded_capture_completion) return;
        completion = std::move(*code_reader_encoded_capture_completion);
        code_reader_encoded_capture_completion.reset();
    }
    operation_active = false;
    code_reader_cancel_button->deactivate();
    refresh_code_reader_selection();
    if (application_closing) return;
    if (completion.error) {
        code_reader_status->copy_label(completion.error->message.c_str());
        return;
    }
    if (!completion.image_file) {
        code_reader_status->copy_label("The selected screen region did not produce a private image.");
        return;
    }
    selected_code_reader_capture = std::move(completion.image_file);
    code_reader_temporary_capture_path = path_to_utf8(selected_code_reader_capture->path());
    refresh_code_reader_selection();
    code_reader_status->copy_label("The screen region is ready. Starting the local scan…");
    scan_code_reader_images(nullptr, nullptr);
}

void redact_code_reader_json(nlohmann::json& value, std::string_view safe_input_label) {
    if (value.is_array()) {
        for (auto& item : value) redact_code_reader_json(item, safe_input_label);
        return;
    }
    if (!value.is_object()) return;
    static constexpr std::array<std::string_view, 8U> private_fields{
        "raw_payload_hex", "text", "url", "gs1_text", "wifi", "contact", "error", "payload_omitted_reason"};
    for (const auto field : private_fields) value.erase(std::string(field));
    for (auto iterator = value.begin(); iterator != value.end(); ++iterator) {
        if (iterator.key() == "path") {
            iterator.value() = safe_input_label;
        } else if (iterator.key() == "payload_included") {
            iterator.value() = false;
        } else if (iterator.key() == "payload_bytes_retained") {
            iterator.value() = 0;
        } else {
            redact_code_reader_json(iterator.value(), safe_input_label);
        }
    }
}

[[nodiscard]] std::optional<std::string> code_reader_transfer_json(bool include_sensitive) {
    if (!code_reader_result_json_valid) return std::nullopt;
    try {
        auto output = code_reader_result_json;
        if (!include_sensitive) {
            if (output.contains("files") && output.at("files").is_array()) {
                auto& files = output["files"];
                for (std::size_t index = 0U; index < files.size(); ++index) {
                    redact_code_reader_json(files[index], "input_" + std::to_string(index + 1U));
                }
            } else {
                redact_code_reader_json(output, "local_input");
            }
            if (output.contains("payload_included")) output["payload_included"] = false;
            if (output.contains("payload_bytes_retained")) output["payload_bytes_retained"] = 0U;
        }
        auto serialized = output.dump(2);
        serialized.push_back('\n');
        if (serialized.size() > kCodeReaderMaximumTransferBytes) return std::nullopt;
        return serialized;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

[[nodiscard]] bool confirm_code_reader_sensitive_transfer() {
    return fl_choice(
        "This scan contains private input paths and may contain decoded passwords, contact details, or private links. Include them in this explicit copy or export?",
        "Cancel", "Continue", nullptr) == 1;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_code_reader_export_path() {
    Fl_Native_File_Chooser chooser;
    chooser.title("Export code scan results as JSON");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    chooser.filter("JSON results\t*.json");
    const int result = chooser.show();
    if (result != 0) {
        if (chooser.errmsg() != nullptr) code_reader_status->copy_label("The JSON export picker could not open.");
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string path_text(selected);
    if (path_text.size() > kMaximumCodeReaderPathBytes) {
        code_reader_status->copy_label("The export path exceeds the supported 16 KiB path limit.");
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(path_text);
        auto extension_utf8 = path.extension().u8string();
        auto extension = fold_ascii(std::string(
            reinterpret_cast<const char*>(extension_utf8.data()), extension_utf8.size()));
        if (extension.empty()) path += ".json";
        else if (extension != ".json") {
            code_reader_status->copy_label("Choose a new output path ending in .json.");
            return std::nullopt;
        }
        std::error_code path_error;
        path = std::filesystem::absolute(path, path_error).lexically_normal();
        if (path_error || path.empty() || path.filename().empty() || path.parent_path().empty()) {
            code_reader_status->copy_label("Choose a complete JSON filename in an existing folder.");
            return std::nullopt;
        }
        std::error_code directory_error;
        if (!std::filesystem::is_directory(path.parent_path(), directory_error) || directory_error) {
            code_reader_status->copy_label("The selected export folder is unavailable.");
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        code_reader_status->copy_label("The export path could not be represented safely.");
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::string> write_new_code_reader_export(
    const std::filesystem::path& path, std::string_view contents) {
    if (contents.empty() || contents.size() > kCodeReaderMaximumTransferBytes) {
        return "The JSON export exceeds the 8 MiB transfer limit.";
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS
            ? "That output already exists. Existing files are never overwritten."
            : "Could not create a new JSON file in the selected folder.";
    }
    bool success = true;
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(contents.size() - offset, 1U << 20U));
        DWORD written = 0U;
        if (WriteFile(file, contents.data() + offset, amount, &written, nullptr) == 0 || written != amount) {
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (success && FlushFileBuffers(file) == 0) success = false;
    if (CloseHandle(file) == 0) success = false;
    if (!success) {
        (void)DeleteFileW(path.c_str());
        return "The complete JSON export could not be written and was removed.";
    }
#else
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                            S_IRUSR | S_IWUSR);
    if (file < 0) {
        return errno == EEXIST ? "That output already exists. Existing files are never overwritten."
                               : "Could not create a new JSON file in the selected folder.";
    }
    bool success = true;
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        const auto written = ::write(file, contents.data() + offset, contents.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) { success = false; break; }
        offset += static_cast<std::size_t>(written);
    }
    if (success && ::fsync(file) != 0) success = false;
    if (::close(file) != 0) success = false;
    if (!success) {
        (void)::unlink(path.c_str());
        return "The complete JSON export could not be written and was removed.";
    }
#endif
    return std::nullopt;
}

void copy_code_reader_results(Fl_Widget*, void*) {
    if (operation_active || !code_reader_result_json_valid) return;
    const bool include_sensitive = code_reader_include_export_payload->value() != 0;
    code_reader_include_export_payload->value(0);
    if (include_sensitive && !confirm_code_reader_sensitive_transfer()) return;
    const auto contents = code_reader_transfer_json(include_sensitive);
    if (!contents) {
        code_reader_status->copy_label("The results are unavailable or exceed the 8 MiB copy/export limit.");
        return;
    }
    if (contents->size() > kCodeReaderMaximumClipboardBytes) {
        code_reader_status->copy_label("The JSON is larger than the 1 MiB clipboard limit. Use Export JSON instead.");
        return;
    }
    Fl::copy(contents->data(), static_cast<int>(contents->size()), 1);
    code_reader_status->copy_label(include_sensitive
        ? "Complete scan JSON copied. The clipboard may now contain private decoded contents."
        : "Safe scan JSON copied. Payloads and local input paths were removed.");
}

void export_code_reader_results(Fl_Widget*, void*) {
    if (operation_active || !code_reader_result_json_valid) return;
    const bool include_sensitive = code_reader_include_export_payload->value() != 0;
    code_reader_include_export_payload->value(0);
    const auto path = choose_code_reader_export_path();
    if (!path) return;
    if (include_sensitive && !confirm_code_reader_sensitive_transfer()) return;
    const auto contents = code_reader_transfer_json(include_sensitive);
    if (!contents) {
        code_reader_status->copy_label("The results are unavailable or exceed the 8 MiB JSON export limit.");
        return;
    }
    if (const auto error = write_new_code_reader_export(*path, *contents)) {
        code_reader_status->copy_label(error->c_str());
        return;
    }
    code_reader_status->copy_label(include_sensitive
        ? "Complete scan JSON exported to a new file. It may contain private decoded contents."
        : "Safe scan JSON exported to a new file. Payloads and local input paths were removed.");
}

void refresh_code_reader_selection() {
    std::string selected_paths;
    for (const auto& path : selected_code_reader_files) {
        if (!selected_paths.empty()) selected_paths.push_back('\n');
        for (const char path_byte : path) {
            const auto character = static_cast<unsigned char>(path_byte);
            if (character == '\n') selected_paths.append("\\n");
            else if (character == '\r') selected_paths.append("\\r");
            else if (character == '\t') selected_paths.append("\\t");
            else if (character < 0x20U || character == 0x7FU) {
                constexpr char hex_digits[] = "0123456789abcdef";
                selected_paths.append("\\x").push_back(hex_digits[character >> 4U]);
                selected_paths.push_back(hex_digits[character & 0x0FU]);
            } else {
                selected_paths.push_back(static_cast<char>(character));
            }
        }
    }
    if (selected_code_reader_capture) {
        if (!selected_paths.empty()) selected_paths.push_back('\n');
        selected_paths.append("[private screen capture, one scan only]");
    }
    code_reader_selection_display->value(selected_paths.c_str());
    const auto total_inputs = selected_code_reader_files.size() + (selected_code_reader_capture ? 1U : 0U);
    const auto count_label = total_inputs == 0U
        ? std::string("No files selected")
        : std::to_string(total_inputs) + " input(s) selected";
    code_reader_selection_count->copy_label(count_label.c_str());
    if (total_inputs == 0U || operation_active) code_reader_scan_button->deactivate();
    else code_reader_scan_button->activate();
    if (operation_active) code_reader_screen_capture_button->deactivate();
    else code_reader_screen_capture_button->activate();
    main_window->redraw();
}

void choose_code_reader_images(Fl_Widget*, void*) {
    if (operation_active) return;
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose files to scan for codes");
    chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
    chooser.filter("Raster images and PDFs\t*.{png,jpg,jpeg,bmp,tif,tiff,webp,pdf}");
    const int result = chooser.show();
    if (result != 0) {
        if (chooser.errmsg() != nullptr) {
            code_reader_status->copy_label("The file picker could not open. Try again or use the CLI runner.");
        }
        return;
    }
    const int count = chooser.count();
    if (count <= 0) return;
    if (static_cast<std::size_t>(count) > kMaximumCodeReaderSelections) {
        code_reader_status->copy_label("Choose no more than 256 image or PDF files at a time.");
        return;
    }

    std::vector<std::string> paths;
    paths.reserve(static_cast<std::size_t>(count));
    std::size_t total_path_bytes = 0U;
    for (int index = 0; index < count; ++index) {
        const char* filename = chooser.filename(index);
        if (filename == nullptr || filename[0] == '\0') {
            code_reader_status->copy_label("The picker returned an empty file path.");
            return;
        }
        std::string path_text(filename);
        if (path_text.size() > kMaximumCodeReaderPathBytes) {
            code_reader_status->copy_label("The selected file paths exceed the desktop input limit.");
            return;
        }
        std::filesystem::path path;
        try {
            path = std::filesystem::u8path(path_text);
        } catch (const std::exception&) {
            code_reader_status->copy_label("A selected image path is not valid UTF-8.");
            return;
        }
        if (!supported_code_reader_path(path)) {
            code_reader_status->copy_label("Select PNG, JPEG, BMP, TIFF, WebP images, or PDF files.");
            return;
        }
        std::error_code file_error;
        const auto selected_status = std::filesystem::symlink_status(path, file_error);
        if (file_error || std::filesystem::is_symlink(selected_status) ||
            !std::filesystem::is_regular_file(selected_status)) {
            code_reader_status->copy_label("Every selected item must be a regular local file without a symbolic link.");
            return;
        }
        const auto canonical_path = std::filesystem::canonical(path, file_error);
        if (file_error) {
            code_reader_status->copy_label("A selected file path could not be resolved safely.");
            return;
        }
        const auto normalized = path_to_utf8(canonical_path);
        if (normalized.size() > kMaximumCodeReaderPathBytes ||
            normalized.size() > kMaximumCodeReaderArgumentBytes - total_path_bytes) {
            code_reader_status->copy_label("The selected file paths exceed the desktop input limit.");
            return;
        }
        total_path_bytes += normalized.size();
        if (std::find(paths.begin(), paths.end(), normalized) != paths.end()) {
            code_reader_status->copy_label("The selection contains the same image more than once.");
            return;
        }
        paths.push_back(normalized);
    }
    selected_code_reader_files = std::move(paths);
    clear_code_reader_transfer_results();
    code_reader_status->copy_label("Files are ready. Scanning starts only when you choose Scan.");
    refresh_code_reader_selection();
}

void clear_code_reader_images(Fl_Widget*, void*) {
    if (operation_active) return;
    selected_code_reader_files.clear();
    selected_code_reader_capture.reset();
    code_reader_temporary_capture_path.clear();
    clear_code_reader_transfer_results();
    code_reader_status->copy_label("Choose local images or PDFs, or capture a screen region.");
    refresh_code_reader_selection();
}

void scan_code_reader_images(Fl_Widget*, void*) {
    if (operation_active) return;
    if (selected_code_reader_files.empty() && !selected_code_reader_capture) {
        code_reader_status->copy_label("Choose one or more supported files before scanning.");
        return;
    }
    if (selected_code_reader_files.size() + (selected_code_reader_capture ? 1U : 0U) >
        kMaximumCodeReaderSelections) {
        code_reader_status->copy_label("Choose no more than 256 files and screen captures at a time.");
        return;
    }
    std::size_t total_path_bytes = 0U;
    for (const auto& file_path : selected_code_reader_files) {
        if (file_path.size() > kMaximumCodeReaderArgumentBytes - total_path_bytes) {
            code_reader_status->copy_label("The selected paths exceed the 64 KiB desktop argument limit.");
            return;
        }
        total_path_bytes += file_path.size();
    }
    if (selected_code_reader_capture) {
        const auto capture_path = path_to_utf8(selected_code_reader_capture->path());
        if (capture_path.size() > kMaximumCodeReaderArgumentBytes - total_path_bytes) {
            code_reader_status->copy_label("The selected files and private screen image exceed the 64 KiB desktop argument limit.");
            return;
        }
    }
    std::vector<std::string> arguments{"code", "scan", "--json", "--max-symbols", "16"};
    const bool include_payload = code_reader_include_payload->value() != 0;
    if (include_payload) {
        arguments.emplace_back("--include-payload");
        arguments.emplace_back("--max-payload-bytes");
        arguments.push_back(std::to_string(kCodeReaderPayloadPerCodeBytes));
        arguments.emplace_back("--max-total-payload-bytes");
        arguments.push_back(std::to_string(kCodeReaderPayloadTotalBytes));
    }
    code_reader_include_payload->value(0);
    arguments.emplace_back("--");
    for (const auto& file_path : selected_code_reader_files) arguments.push_back(file_path);
    auto capture_manifest = selected_code_reader_capture;
    if (capture_manifest) arguments.push_back(path_to_utf8(capture_manifest->path()));
    code_reader_result_json_valid = false;
    code_reader_result_json = nlohmann::json{};
    code_reader_include_export_payload->value(0);
    code_reader_copy_button->deactivate();
    code_reader_export_button->deactivate();
    code_reader_result_buffer->text("Working...");
    code_reader_temporary_capture_path = capture_manifest
        ? path_to_utf8(capture_manifest->path()) : std::string{};
    launch_cli_operation(std::move(arguments), ResultTarget::code_reader, std::move(capture_manifest));
    selected_code_reader_capture.reset();
    refresh_code_reader_selection();
}

struct BuilderPayloadDraft {
    nlohmann::json item;
    std::size_t input_bytes{};
};

[[nodiscard]] std::string input_value(const Fl_Input* input) {
    const char* value = input->value();
    return value == nullptr ? std::string{} : std::string(value);
}

[[nodiscard]] bool add_builder_field(std::size_t& total_bytes, std::string_view value,
                                     std::size_t maximum_bytes, std::string_view field_name,
                                     std::string& error) {
    if (value.size() > maximum_bytes || value.size() > (64U << 10U) - total_bytes) {
        error = std::string(field_name) + " exceeds the supported size limit.";
        return false;
    }
    total_bytes += value.size();
    return true;
}

[[nodiscard]] std::vector<std::string> split_nonempty_lines(std::string_view value) {
    std::vector<std::string> lines;
    std::size_t cursor = 0U;
    while (cursor <= value.size()) {
        const auto newline = value.find('\n', cursor);
        const auto end = newline == std::string_view::npos ? value.size() : newline;
        auto line = value.substr(cursor, end - cursor);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);
        if (!line.empty()) lines.emplace_back(line);
        if (newline == std::string_view::npos) break;
        cursor = newline + 1U;
    }
    return lines;
}

[[nodiscard]] std::optional<BuilderPayloadDraft>
collect_builder_payload(std::string& error) {
    BuilderPayloadDraft draft;
    auto& item = draft.item;
    switch (code_builder_payload_type->value()) {
    case 0: {
        auto value = input_value(code_builder_text_value);
        if (!add_builder_field(draft.input_bytes, value, 2U << 10U, "Text", error)) return std::nullopt;
        const auto symbology_index = code_builder_symbology->value();
        if (symbology_index < 0 || symbology_index > 1) {
            error = "Choose QR or Code 128 for plain text.";
            return std::nullopt;
        }
        constexpr std::array<std::string_view, 2U> symbologies{"qr", "code128"};
        item = {{"type", "text"}, {"text", std::move(value)},
            {"symbology", symbologies[static_cast<std::size_t>(symbology_index)]}};
        break;
    }
    case 1: {
        auto value = input_value(code_builder_url_value);
        if (!add_builder_field(draft.input_bytes, value, nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes,
                               "URL", error)) return std::nullopt;
        item = {{"type", "url"}, {"url", std::move(value)}};
        break;
    }
    case 2: {
        auto formatted_name = input_value(code_builder_contact_formatted_name);
        auto family_name = input_value(code_builder_contact_family_name);
        auto given_name = input_value(code_builder_contact_given_name);
        auto additional_name = input_value(code_builder_contact_additional_name);
        auto prefix = input_value(code_builder_contact_prefix);
        auto suffix = input_value(code_builder_contact_suffix);
        auto organization = input_value(code_builder_contact_organization);
        auto url = input_value(code_builder_contact_url);
        const std::array<std::pair<std::string_view, std::string_view>, 8U> fields{{
            {"Formatted name", formatted_name}, {"Family name", family_name},
            {"Given name", given_name}, {"Additional name", additional_name},
            {"Prefix", prefix}, {"Suffix", suffix}, {"Organization", organization}, {"URL", url}}};
        for (const auto& [name, value] : fields) {
            if (!add_builder_field(draft.input_bytes, value,
                    nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes, name, error)) return std::nullopt;
        }
        auto phones = split_nonempty_lines(input_value(code_builder_contact_phones));
        auto emails = split_nonempty_lines(input_value(code_builder_contact_emails));
        if (phones.size() > nudglet::diagnostics::kQrBarcodeBuilderMaximumContactItems ||
            emails.size() > nudglet::diagnostics::kQrBarcodeBuilderMaximumContactItems) {
            error = "Contact lists support up to eight phone numbers and eight email addresses.";
            return std::nullopt;
        }
        for (const auto& phone : phones) {
            if (!add_builder_field(draft.input_bytes, phone,
                    nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes, "Phone number", error)) return std::nullopt;
        }
        for (const auto& email : emails) {
            if (!add_builder_field(draft.input_bytes, email,
                    nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes, "Email address", error)) return std::nullopt;
        }
        item = {{"type", "contact"}, {"formatted_name", std::move(formatted_name)},
            {"family_name", std::move(family_name)}, {"given_name", std::move(given_name)},
            {"additional_name", std::move(additional_name)}, {"prefix", std::move(prefix)},
            {"suffix", std::move(suffix)}, {"organization", std::move(organization)},
            {"url", std::move(url)}, {"phone_numbers", std::move(phones)},
            {"email_addresses", std::move(emails)}};
        break;
    }
    case 3: {
        auto ssid = input_value(code_builder_wifi_ssid);
        auto password = input_value(code_builder_wifi_password);
        if (!add_builder_field(draft.input_bytes, ssid, 32U, "Network name", error) ||
            !add_builder_field(draft.input_bytes, password,
                nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes, "Wi-Fi password", error)) {
            return std::nullopt;
        }
        const auto authentication_index = code_builder_wifi_authentication->value();
        if (authentication_index < 0 || authentication_index > 2) {
            error = "Choose open, WPA, or WEP Wi-Fi authentication.";
            return std::nullopt;
        }
        constexpr std::array<std::string_view, 3U> authentication{"open", "wpa", "wep"};
        item = {{"type", "wifi"}, {"ssid", std::move(ssid)}, {"password", std::move(password)},
            {"authentication", authentication[static_cast<std::size_t>(authentication_index)]},
            {"hidden", code_builder_wifi_hidden->value() != 0}};
        break;
    }
    case 4: {
        auto timestamp = input_value(code_builder_event_timestamp);
        auto uid = input_value(code_builder_event_uid);
        auto start = input_value(code_builder_event_start);
        auto end = input_value(code_builder_event_end);
        auto summary = input_value(code_builder_event_summary);
        auto location = input_value(code_builder_event_location);
        auto description = input_value(code_builder_event_description);
        const std::array<std::pair<std::string_view, std::string_view>, 7U> fields{{
            {"Created UTC time", timestamp}, {"Event ID", uid}, {"Start UTC time", start},
            {"End UTC time", end}, {"Summary", summary}, {"Location", location}, {"Description", description}}};
        for (const auto& [name, value] : fields) {
            if (!add_builder_field(draft.input_bytes, value,
                    nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes, name, error)) return std::nullopt;
        }
        item = {{"type", "event"}, {"dtstamp_utc", std::move(timestamp)}, {"uid", std::move(uid)},
            {"start_utc", std::move(start)}, {"end_utc", std::move(end)},
            {"summary", std::move(summary)}, {"location", std::move(location)},
            {"description", std::move(description)}};
        break;
    }
    case 5: {
        auto identifier = input_value(code_builder_product_identifier);
        if (!add_builder_field(draft.input_bytes, identifier,
                nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes, "Product identifier", error)) {
            return std::nullopt;
        }
        const auto symbology_index = code_builder_symbology->value();
        if (symbology_index < 0 || symbology_index > 3) {
            error = "Choose QR, Code 128, EAN-13, or UPC-A.";
            return std::nullopt;
        }
        constexpr std::array<std::string_view, 4U> symbologies{"qr", "code128", "ean13", "upca"};
        item = {{"type", "product"}, {"identifier", std::move(identifier)},
            {"symbology", symbologies[static_cast<std::size_t>(symbology_index)]}};
        break;
    }
    default:
        error = "Choose a supported payload type.";
        return std::nullopt;
    }
    return draft;
}

[[nodiscard]] std::string selected_builder_correction() {
    const auto index = code_builder_correction->value();
    constexpr std::array<std::string_view, 4U> levels{"L", "M", "Q", "H"};
    if (index < 0 || index >= static_cast<int>(levels.size())) return "M";
    return std::string(levels[static_cast<std::size_t>(index)]);
}

void refresh_builder_queue() {
    std::string preview;
    for (std::size_t index = 0U; index < code_builder_sheet_items.size(); ++index) {
        const auto& item = code_builder_sheet_items[index];
        if (!preview.empty()) preview.push_back('\n');
        preview.append(std::to_string(index + 1U)).append(". ")
            .append(item.value("type", std::string("payload")));
        const auto payload_type = item.value("type", std::string{});
        if (payload_type == "product" || payload_type == "text") {
            preview.append(" / ").append(item.value("symbology", std::string("qr")));
        } else {
            preview.append(" / qr");
        }
    }
    code_builder_sheet_preview->value(preview.c_str());
    const auto count_label = std::to_string(code_builder_sheet_items.size()) + " item(s) queued";
    code_builder_sheet_count->copy_label(count_label.c_str());
    if (code_builder_sheet_items.empty()) {
        code_builder_sheet_button->deactivate();
        code_builder_clear_sheet_button->deactivate();
    } else {
        code_builder_sheet_button->activate();
        code_builder_clear_sheet_button->activate();
    }
}

void payload_type_changed(Fl_Widget*, void*) {
    code_builder_text_group->hide();
    code_builder_url_group->hide();
    code_builder_contact_group->hide();
    code_builder_wifi_group->hide();
    code_builder_event_group->hide();
    code_builder_product_group->hide();
    switch (code_builder_payload_type->value()) {
    case 0: code_builder_text_group->show(); break;
    case 1: code_builder_url_group->show(); break;
    case 2: code_builder_contact_group->show(); break;
    case 3: code_builder_wifi_group->show(); break;
    case 4: code_builder_event_group->show(); break;
    case 5: code_builder_product_group->show(); break;
    default: code_builder_text_group->show(); break;
    }
    code_builder_symbology->clear();
    if (code_builder_payload_type->value() == 0) {
        code_builder_symbology->add("QR Code");
        code_builder_symbology->add("Code 128");
        code_builder_symbology->value(0);
        code_builder_symbology->activate();
    } else if (code_builder_payload_type->value() == 5) {
        for (const char* symbology : {"QR Code", "Code 128", "EAN-13", "UPC-A"})
            code_builder_symbology->add(symbology);
        code_builder_symbology->value(0);
        code_builder_symbology->activate();
    } else {
        code_builder_symbology->add("QR Code");
        code_builder_symbology->value(0);
        code_builder_symbology->deactivate();
    }
    code_builder_form_scroll->position(0, 0);
    code_builder_form_scroll->redraw();
}

void wifi_authentication_changed(Fl_Widget*, void*) {
    if (code_builder_wifi_authentication->value() == 0) {
        code_builder_wifi_password->value("");
        code_builder_wifi_password->deactivate();
    } else {
        code_builder_wifi_password->activate();
    }
}

[[nodiscard]] std::optional<std::string> choose_new_svg_path(const char* title) {
    Fl_Native_File_Chooser chooser;
    chooser.title(title);
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    chooser.filter("SVG vector image\t*.svg");
    const int result = chooser.show();
    if (result != 0) {
        if (chooser.errmsg() != nullptr) {
            code_builder_status->copy_label("The SVG save picker could not open.");
        }
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string filename_text(filename);
    if (filename_text.size() > kMaximumCodeReaderPathBytes) {
        code_builder_status->copy_label("The output path exceeds the supported path limit.");
        return std::nullopt;
    }

    std::filesystem::path output_path;
    try {
        output_path = std::filesystem::u8path(filename_text);
    } catch (const std::exception&) {
        code_builder_status->copy_label("The output path is not valid UTF-8.");
        return std::nullopt;
    }
    auto extension_utf8 = output_path.extension().u8string();
    auto extension = fold_ascii(std::string(
        reinterpret_cast<const char*>(extension_utf8.data()), extension_utf8.size()));
    if (extension.empty()) {
        output_path += ".svg";
    } else if (extension != ".svg") {
        code_builder_status->copy_label("Choose a new output path ending in .svg.");
        return std::nullopt;
    }
    std::error_code path_error;
    output_path = std::filesystem::absolute(output_path, path_error).lexically_normal();
    if (path_error || output_path.empty() || output_path.filename().empty()) {
        code_builder_status->copy_label("The SVG output path could not be resolved.");
        return std::nullopt;
    }
    const auto output_directory = output_path.parent_path();
    if (!std::filesystem::is_directory(output_directory, path_error) || path_error) {
        code_builder_status->copy_label("Choose an existing folder for the SVG output.");
        return std::nullopt;
    }
    const auto existing_status = std::filesystem::symlink_status(output_path, path_error);
    if (path_error && path_error != std::errc::no_such_file_or_directory) {
        code_builder_status->copy_label("The selected output path could not be checked safely.");
        return std::nullopt;
    }
    if (!path_error && existing_status.type() != std::filesystem::file_type::not_found) {
        code_builder_status->copy_label("That path already exists. Choose a different output name; Nudglet never replaces files.");
        return std::nullopt;
    }
    const auto output_path_text = path_to_utf8(output_path);
    if (output_path_text.size() > kMaximumCodeReaderPathBytes) {
        code_builder_status->copy_label("The resolved output path exceeds the supported path limit.");
        return std::nullopt;
    }
    return output_path_text;
}

[[nodiscard]] std::optional<std::string> serialize_builder_request(const nlohmann::json& items) {
    try {
        const auto request = nlohmann::json{{"items", items}};
        auto serialized = request.dump();
        if (serialized.empty() || serialized.size() > (1U << 20U)) {
            code_builder_status->copy_label("The request exceeds the local 1 MiB manifest limit.");
            return std::nullopt;
        }
        return serialized;
    } catch (const nlohmann::json::exception&) {
        code_builder_status->copy_label("The request contains text that cannot be represented as UTF-8 JSON.");
        return std::nullopt;
    }
}

void run_code_builder(std::vector<nlohmann::json> items, bool printable_sheet) {
    if (operation_active) return;
    if (items.empty() || items.size() > nudglet::diagnostics::kQrBarcodeBuilderMaximumBatchItems) {
        code_builder_status->copy_label("Choose at least one payload and no more than 128 for a sheet.");
        return;
    }
    const auto correction = selected_builder_correction();
    std::size_t columns = 0U;
    std::size_t rows = 0U;
    if (printable_sheet) {
        const int selected_columns = code_builder_sheet_columns->value();
        const int selected_rows = code_builder_sheet_rows->value();
        if (selected_columns < 0 || selected_columns >= 16 || selected_rows < 0 || selected_rows >= 16) {
            code_builder_status->copy_label("Choose sheet dimensions from 1 to 16 columns and rows.");
            return;
        }
        columns = static_cast<std::size_t>(selected_columns + 1);
        rows = static_cast<std::size_t>(selected_rows + 1);
        if (items.size() > columns * rows) {
            code_builder_status->copy_label("The selected sheet grid has fewer cells than queued items.");
            return;
        }
    } else if (items.size() != 1U) {
        code_builder_status->copy_label("A single-symbol SVG contains exactly one payload.");
        return;
    }
    nlohmann::json request_items = nlohmann::json::array();
    for (auto& item : items) request_items.push_back(std::move(item));
    const auto serialized = serialize_builder_request(request_items);
    if (!serialized) return;
    const auto output_path = choose_new_svg_path(printable_sheet
        ? "Save new printable code sheet as SVG" : "Save new code symbol as SVG");
    if (!output_path) return;
    auto manifest = create_private_request_manifest(*serialized);
    if (!manifest) {
        code_builder_status->copy_label("A private temporary request file could not be created. No payload was sent.");
        return;
    }
    const auto manifest_path_text = path_to_utf8(manifest->path());
    if (manifest_path_text.size() > kMaximumCodeReaderPathBytes) {
        code_builder_status->copy_label("The private request path exceeds the supported path limit.");
        return;
    }
    std::vector<std::string> arguments{"code", "build", "--request", manifest_path_text,
        "--error-correction", correction};
    if (printable_sheet) {
        arguments.emplace_back("--sheet");
        arguments.push_back(*output_path);
        arguments.emplace_back("--sheet-columns");
        arguments.push_back(std::to_string(columns));
        arguments.emplace_back("--sheet-rows");
        arguments.push_back(std::to_string(rows));
    } else {
        arguments.emplace_back("--output");
        arguments.push_back(*output_path);
    }
    arguments.emplace_back("--json");
    launch_cli_operation(std::move(arguments), ResultTarget::code_builder, std::move(manifest));
}

void add_builder_payload_to_sheet(Fl_Widget*, void*) {
    if (operation_active) return;
    if (code_builder_sheet_items.size() >= nudglet::diagnostics::kQrBarcodeBuilderMaximumBatchItems) {
        code_builder_status->copy_label("The printable sheet queue is limited to 128 items.");
        return;
    }
    std::string error;
    auto draft = collect_builder_payload(error);
    if (!draft) {
        code_builder_status->copy_label(error.c_str());
        return;
    }
    std::size_t item_bytes{};
    try {
        item_bytes = draft->item.dump().size();
    } catch (const nlohmann::json::exception&) {
        code_builder_status->copy_label("The payload contains text that cannot be represented as UTF-8 JSON.");
        return;
    }
    if (item_bytes > (1U << 20U) - code_builder_sheet_manifest_bytes) {
        code_builder_status->copy_label("The printable sheet request exceeds the 1 MiB local manifest limit.");
        return;
    }
    if (draft->input_bytes > nudglet::diagnostics::kQrBarcodeBuilderMaximumBatchPayloadBytes -
                                 code_builder_sheet_input_bytes) {
        code_builder_status->copy_label("The printable sheet payload is limited to 64 KiB in total.");
        return;
    }
    code_builder_sheet_manifest_bytes += item_bytes;
    code_builder_sheet_input_bytes += draft->input_bytes;
    code_builder_sheet_items.push_back(std::move(draft->item));
    refresh_builder_queue();
    code_builder_status->copy_label("Payload added. Its values remain hidden from the sheet preview.");
}

void clear_builder_sheet(Fl_Widget*, void*) {
    if (operation_active) return;
    code_builder_sheet_items = nlohmann::json::array();
    code_builder_sheet_manifest_bytes = 0U;
    code_builder_sheet_input_bytes = 0U;
    refresh_builder_queue();
    code_builder_status->copy_label("Printable sheet queue cleared.");
}

void create_single_builder_svg(Fl_Widget*, void*) {
    if (operation_active) return;
    std::string error;
    auto draft = collect_builder_payload(error);
    if (!draft) {
        code_builder_status->copy_label(error.c_str());
        return;
    }
    std::vector<nlohmann::json> items;
    items.push_back(std::move(draft->item));
    run_code_builder(std::move(items), false);
}

void create_builder_sheet_svg(Fl_Widget*, void*) {
    if (operation_active) return;
    if (code_builder_sheet_items.empty()) {
        code_builder_status->copy_label("Add one or more payloads to the sheet queue first.");
        return;
    }
    std::vector<nlohmann::json> items;
    items.reserve(code_builder_sheet_items.size());
    for (const auto& item : code_builder_sheet_items) items.push_back(item);
    run_code_builder(std::move(items), true);
}

void cancel_code_builder(Fl_Widget*, void*) {
    if (!operation_active) return;
    operation_cancellation.request_stop();
    code_builder_cancel_button->deactivate();
    code_builder_status->copy_label("Cancellation requested. The temporary request will be removed when the local process exits.");
}

void cancel_local_command(Fl_Widget*, void*) {
    if (!operation_active) return;
    operation_cancellation.request_stop();
    cancel_command_button->deactivate();
    status_box->copy_label("Cancellation requested...");
}

void cancel_code_reader(Fl_Widget*, void*) {
    if (!operation_active) return;
    operation_cancellation.request_stop();
    code_reader_cancel_button->deactivate();
    code_reader_status->copy_label("Cancellation requested...");
}

void close_application(Fl_Widget*, void*) {
    // FLTK turns Escape into a callback with FL_REASON_CANCELLED (Fl::handle_
    // in Fl.cxx). Escape must never quit the application.
    const bool escape = Fl::callback_reason() == FL_REASON_CANCELLED ||
        ((Fl::event() == FL_KEYBOARD || Fl::event() == FL_SHORTCUT) &&
         Fl::event_key() == FL_Escape);
    if (escape) {
        if (operation_active) {
            operation_cancellation.request_stop();
            status_box->copy_label("Cancellation requested. Use the window close button to exit after the operation stops.");
        }
        return;
    }
    if (operation_active) {
        const int choice = fl_choice("A local operation is still running. Close Nudglet anyway?",
                                     "Keep running", "Close", nullptr);
        if (choice != 1) return;
    }
    {
        std::lock_guard lock(command_result_mutex);
        application_closing = true;
        command_result_pending = false;
    }
    operation_cancellation.request_stop();
    if (code_reader_capture_prompt != nullptr) code_reader_capture_prompt->hide();
    if (code_reader_region_window != nullptr) code_reader_region_window->hide();
    if (operation_thread.joinable()) operation_thread.join();
    main_window->hide();
}

[[nodiscard]] std::string state_label(ImplementationState state) {
    switch (state) {
    case ImplementationState::complete: return "Available";
    case ImplementationState::in_progress: return "In progress";
    case ImplementationState::not_started: return "Planned";
    }
    return "Unknown";
}

[[nodiscard]] std::string join_values(std::span<const std::string_view> values) {
    if (values.empty()) return "Not declared";
    std::string result;
    for (std::size_t index = 0U; index < values.size(); ++index) {
        if (index != 0U) result.append("\n");
        result.append("• ").append(values[index]);
    }
    return result;
}

[[nodiscard]] std::string permission_summary(const CapabilityDescriptor& descriptor) {
    if (descriptor.required_permissions.empty()) return "No special permission is listed.";
    std::string result = "This tool may require: ";
    for (std::size_t index = 0U; index < descriptor.required_permissions.size(); ++index) {
        if (index != 0U) result.append(", ");
        result.append(nudglet::capabilities::to_string(descriptor.required_permissions[index]));
    }
    result.append(". Nudglet requests access only when the selected workflow needs it.");
    return result;
}

[[nodiscard]] std::string fold_ascii(std::string_view value) {
    std::string folded(value);
    std::transform(folded.begin(), folded.end(), folded.begin(), [](unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    return folded;
}

void show_selected_capability() {
    const auto row = capability_browser->value();
    if (row <= 0 || static_cast<std::size_t>(row) > visible_capabilities.size()) {
        selected_capability_id.clear();
        detail_category->copy_label("CAPABILITY");
        detail_title->copy_label("Select a tool");
        detail_description->copy_label("Browse the local capability catalog to see what each tool accepts and returns.");
        detail_state->copy_label("Implementation status: in progress");
        detail_inputs->copy_label("Inputs:");
        detail_outputs->copy_label("Outputs:");
        detail_permissions->copy_label("All catalog information is stored locally.");
        capability_browser->copy_tooltip(nullptr);
        detail_title->copy_tooltip(nullptr);
        detail_description->copy_tooltip(nullptr);
        detail_inputs->copy_tooltip(nullptr);
        detail_outputs->copy_tooltip(nullptr);
        detail_permissions->copy_tooltip(nullptr);
        copy_id_button->deactivate();
        main_window->redraw();
        return;
    }
    const auto& descriptor = visible_capabilities[static_cast<std::size_t>(row - 1)]->descriptor;
    selected_capability_id.assign(descriptor.identifier);
    const auto category = std::string(nudglet::capabilities::to_string(descriptor.category));
    const auto state = state_label(descriptor.implementation_state);
    detail_category->copy_label(category.c_str());
    detail_title->copy_label(std::string(descriptor.name).c_str());
    detail_description->copy_label(std::string(descriptor.description).c_str());
    detail_state->copy_label(("Implementation status: " + state).c_str());
    detail_inputs->copy_label(("Inputs:\n" + join_values(descriptor.supported_input_formats)).c_str());
    detail_outputs->copy_label(("Outputs:\n" + join_values(descriptor.supported_output_formats)).c_str());
    detail_permissions->copy_label(permission_summary(descriptor).c_str());
    capability_browser->copy_tooltip(std::string(descriptor.name).c_str());
    detail_title->copy_tooltip(std::string(descriptor.name).c_str());
    detail_description->copy_tooltip(std::string(descriptor.description).c_str());
    detail_inputs->copy_tooltip(detail_inputs->label());
    detail_outputs->copy_tooltip(detail_outputs->label());
    detail_permissions->copy_tooltip(permission_summary(descriptor).c_str());
    copy_id_button->activate();
    main_window->redraw();
}

void refresh_capabilities() {
    capability_browser->clear();
    visible_capabilities.clear();
    const auto query = fold_ascii(search_input->value() == nullptr ? "" : search_input->value());
    const auto selected_category = category_choice->value() - 1;
    for (const auto& capability : nudglet::capabilities::all_capabilities()) {
        const auto& descriptor = capability.descriptor;
        if (selected_category >= 0 &&
            static_cast<std::size_t>(selected_category) < categories.size() &&
            descriptor.category != categories[static_cast<std::size_t>(selected_category)]) {
            continue;
        }
        if (!query.empty()) {
            const auto searchable = fold_ascii(std::string(descriptor.name) + " " +
                std::string(descriptor.description) + " " + std::string(descriptor.search_keywords));
            if (searchable.find(query) == std::string::npos) continue;
        }
        capability_browser->add(std::string(descriptor.name).c_str());
        visible_capabilities.push_back(&capability);
    }
    capability_browser->value(0);
    capability_browser->vposition(0);
    capability_browser->hposition(0);
    show_selected_capability();
    status_box->copy_label((std::to_string(visible_capabilities.size()) +
                            " of 100 local tools").c_str());
}

void copy_selected_id(Fl_Widget*, void*) {
    if (selected_capability_id.empty()) return;
    Fl::copy(selected_capability_id.c_str(), static_cast<int>(selected_capability_id.size()), 1);
    status_box->copy_label("Capability ID copied to the system clipboard.");
}

void search_changed(Fl_Widget*, void*) { refresh_capabilities(); }

void category_changed(Fl_Widget*, void*) { refresh_capabilities(); }

void browser_changed(Fl_Widget*, void*) { show_selected_capability(); }

void show_command_palette(Fl_Widget*, void* context) {
    static_cast<nudglet::desktop::CommandPaletteWorkspace*>(context)->show();
}

} // namespace

int main() {
    auto desktop_preferences = nudglet::desktop::DesktopPreferences::load();
    desktop_preferences.apply();
    auto* window = make_dashboard();
    auto engine_signature_trust = std::make_shared<nudglet::engines::EngineSignatureTrustStore>();
    nudglet::engines::EngineManagerOptions engine_manager_options;
    engine_manager_options.signature_verifier = engine_signature_trust->verifier();
    std::shared_ptr<nudglet::engines::EngineStore> engine_store;
    std::string engine_storage_status;
    auto engine_data_directory = nudglet::platform::ensure_user_application_directory(
        nudglet::platform::ApplicationDirectoryKind::data);
    if (const auto* error = std::get_if<nudglet::OperationError>(&engine_data_directory)) {
        engine_storage_status = error->message;
    } else {
        auto engine_store_directory = nudglet::platform::ensure_private_directory(
            std::get<std::filesystem::path>(std::move(engine_data_directory)) / "Engines");
        if (const auto* error = std::get_if<nudglet::OperationError>(&engine_store_directory)) {
            engine_storage_status = error->message;
        } else {
            auto local_store = std::make_shared<nudglet::engines::LocalArchiveEngineStore>(
                std::get<std::filesystem::path>(std::move(engine_store_directory)));
            engine_store = std::move(local_store);
        }
    }
    nudglet::engines::EngineManager engine_manager(std::move(engine_store), std::move(engine_manager_options));
    nudglet::desktop::EngineManagerWorkspace engine_manager_workspace(
        *workspace_tabs, engine_manager, engine_signature_trust, std::move(engine_storage_status));
    nudglet::desktop::DesktopSettingsWorkspace desktop_settings_workspace(
        *workspace_tabs, desktop_preferences, *window);
    nudglet::desktop::AiProvenanceInspectorWorkspace ai_provenance_inspector(*workspace_tabs);
    nudglet::desktop::AlphaEdgeHaloRepairWorkspace alpha_edge_halo_repair(*workspace_tabs);
    nudglet::desktop::AnimatedImageIntegrityWorkspace animated_image_integrity(*workspace_tabs);
    nudglet::desktop::AudioGapInspectorWorkspace audio_gap_inspector(*workspace_tabs);
    nudglet::desktop::AudioTranscriberWorkspace audio_transcriber(*workspace_tabs);
    nudglet::desktop::BatchActionQueueWorkspace batch_action_queue(*workspace_tabs,
        [](bool active) {
            if (active) {
                if (operation_active) return false;
                operation_active = true;
                run_command_button->deactivate();
                cancel_command_button->deactivate();
                return true;
            }
            operation_active = false;
            run_command_button->activate();
            cancel_command_button->deactivate();
            main_window->redraw();
            return true;
        });
    nudglet::desktop::BatchLinkExtractorWorkspace batch_link_extractor(*workspace_tabs);
    nudglet::desktop::BrokenLinkCheckerWorkspace broken_link_checker(*workspace_tabs);
    nudglet::desktop::BuildLogRootCauseWorkspace build_log_root_cause(*workspace_tabs);
    nudglet::desktop::ArchiveInspectorWorkspace archive_inspector(*workspace_tabs);
    nudglet::desktop::ArchiveSafetyPreflightWorkspace archive_safety_preflight(*workspace_tabs);
    nudglet::desktop::BinaryHexInspectorWorkspace binary_hex_inspector(*workspace_tabs);
    nudglet::desktop::AudioVideoSyncDiagnoserWorkspace audio_video_sync_diagnoser(*workspace_tabs);
    nudglet::desktop::CorruptMediaTriageWorkspace corrupt_media_triage(*workspace_tabs);
    nudglet::desktop::DocumentPhotoRectifierWorkspace document_photo_rectifier(*workspace_tabs);
    nudglet::desktop::VisualDifferenceAlignmentWorkspace visual_difference_alignment(*workspace_tabs);
    nudglet::desktop::RegexWorkbenchWorkspace regex_workbench(*workspace_tabs);
    nudglet::desktop::VisualDuplicateClustererWorkspace visual_duplicate_clusterer(*workspace_tabs);
    nudglet::desktop::LocalNetworkDropWorkspace local_network_drop(*workspace_tabs);
    nudglet::desktop::LinkRescueWorkspace link_rescue(*workspace_tabs);
    nudglet::desktop::LogTimelineCorrelatorWorkspace log_timeline_correlator(*workspace_tabs);
    nudglet::desktop::CrossDeviceHandoffWorkspace cross_device_handoff(
        *workspace_tabs, nullptr, nullptr, []() -> std::optional<std::string> {
            auto result = latest_dashboard_result();
            if (result.empty()) return std::nullopt;
            return result;
        });
    nudglet::desktop::CitationDoiAuditorWorkspace citation_doi_auditor(*workspace_tabs);
    nudglet::desktop::DomainHomographInspectorWorkspace domain_homograph_inspector(*workspace_tabs);
    nudglet::desktop::DnsTlsDiagnoserWorkspace dns_tls_diagnoser(*workspace_tabs);
    nudglet::desktop::HttpResponseDiagnoserWorkspace http_response_diagnoser(*workspace_tabs);
    nudglet::desktop::ImagePrintSizeWorkspace image_print_size(*workspace_tabs);
    nudglet::desktop::ImageColorProfileWorkspace image_color_profile(*workspace_tabs);
    nudglet::desktop::ImageFormatCompatibilityWorkspace image_format_compatibility(*workspace_tabs);
    nudglet::desktop::ImageMetadataPrivacyAuditorWorkspace image_metadata_privacy_auditor(*workspace_tabs);
    nudglet::desktop::MediaMetadataPrivacyCleanerWorkspace media_metadata_privacy_cleaner(*workspace_tabs);
    nudglet::desktop::ConfigurationFileDoctorWorkspace configuration_file_doctor(*workspace_tabs);
    nudglet::desktop::DrivePreflightWorkspace drive_preflight(*workspace_tabs);
    nudglet::desktop::FileIdentityWorkspace file_identity(*workspace_tabs);
    nudglet::desktop::DependencySbomAuditorWorkspace dependency_sbom_auditor(*workspace_tabs);
    nudglet::desktop::GitPatchInspectorWorkspace git_patch_inspector(*workspace_tabs);
    nudglet::desktop::EmailAttachmentExtractorWorkspace email_attachment_extractor(*workspace_tabs);
    nudglet::desktop::EmailAuthenticationWorkspace email_authentication(*workspace_tabs);
    nudglet::desktop::JwtInspectorWorkspace jwt_inspector(*workspace_tabs);
    nudglet::desktop::PemBundleInspectorWorkspace pem_bundle_inspector(*workspace_tabs);
    nudglet::desktop::EncodingLineEndingDoctorWorkspace encoding_line_ending_doctor(*workspace_tabs);
    nudglet::desktop::OpenApiContractDiffWorkspace openapi_contract_diff(*workspace_tabs);
    nudglet::desktop::EmailThreadCleanerWorkspace email_thread_cleaner(*workspace_tabs);
    nudglet::desktop::TerminologyAuditorWorkspace terminology_auditor(*workspace_tabs);
    nudglet::desktop::TextSecretScrubberWorkspace text_secret_scrubber(*workspace_tabs);
    nudglet::desktop::StructuredDataWorkbenchWorkspace structured_data_workbench(*workspace_tabs);
    nudglet::desktop::JsonSchemaWorkbenchWorkspace json_schema_workbench(*workspace_tabs);
    nudglet::desktop::ExifTimestampCorrectorWorkspace exif_timestamp_corrector(*workspace_tabs);
    nudglet::desktop::ExactDuplicateFinderWorkspace exact_duplicate_finder(*workspace_tabs);
    nudglet::desktop::FileFolderContentDiffWorkspace file_folder_content_diff(*workspace_tabs);
    nudglet::desktop::FilenamePortabilityWorkspace filename_portability(*workspace_tabs);
    nudglet::desktop::FolderSnapshotWorkspace folder_snapshot(*workspace_tabs);
    nudglet::desktop::HarPrivacySanitizerWorkspace har_privacy_sanitizer(*workspace_tabs);
    nudglet::desktop::HarTimelineExplorerWorkspace har_timeline_explorer(*workspace_tabs);
    nudglet::desktop::IcsCalendarRepairWorkspace ics_calendar_repair(*workspace_tabs);
    nudglet::desktop::LoudnessClippingAuditorWorkspace loudness_clipping_auditor(*workspace_tabs);
    nudglet::desktop::MediaCompatibilityDoctorWorkspace media_compatibility_doctor(*workspace_tabs);
    nudglet::desktop::NearDuplicateDocumentFinderWorkspace near_duplicate_documents(*workspace_tabs);
    nudglet::desktop::QuickCaptureShelfWorkspace quick_capture_shelf(*workspace_tabs, latest_dashboard_result);
    nudglet::desktop::RedirectChainAuditorWorkspace redirect_chain_auditor(*workspace_tabs);
    nudglet::desktop::ReleaseArtifactPreflightWorkspace release_artifact_preflight(*workspace_tabs);
    nudglet::desktop::SqlSchemaMigrationDiffWorkspace sql_schema_migration_diff(*workspace_tabs);
    nudglet::desktop::ScreenToTableWorkspace screen_to_table(
        *workspace_tabs, {.engine_manager = &engine_manager});
    auto table_rescue_pdfium = nudglet::desktop::make_table_rescue_pdfium_provider();
    nudglet::desktop::TableRescueWorkspaceProviders table_rescue_providers;
    table_rescue_providers.pdf_evidence = std::move(table_rescue_pdfium.evidence);
    table_rescue_providers.pdf_coverage_notes = std::move(table_rescue_pdfium.coverage_notes);
    table_rescue_providers.engine_manager = &engine_manager;
    nudglet::desktop::TableRescueWorkspace table_rescue(*workspace_tabs,
                                                         std::move(table_rescue_providers));
    nudglet::desktop::ScanBatchDeskewerWorkspace scan_batch_deskewer(*workspace_tabs);
    nudglet::desktop::PdfSubmissionPreflightWorkspace pdf_submission_preflight(*workspace_tabs);
    nudglet::desktop::PdfTargetSizeOptimizerWorkspace keep_this_page_sharp(*workspace_tabs);
    nudglet::desktop::PdfGeometryNormalizerWorkspace pdf_geometry_normalizer(*workspace_tabs);
    nudglet::desktop::PdfStructureDoctorWorkspace pdf_structure_doctor(*workspace_tabs);
    nudglet::desktop::PdfRedactionVerifierWorkspace pdf_redaction_verifier(*workspace_tabs);
    nudglet::desktop::TruePdfRedactionWorkspace true_pdf_redaction(*workspace_tabs);
    nudglet::desktop::PdfFontGlyphAuditorWorkspace pdf_font_glyph_auditor(*workspace_tabs);
    nudglet::desktop::PdfFormAnnotationIntegrityDoctorWorkspace pdf_form_annotation_doctor(*workspace_tabs);
    nudglet::desktop::SearchablePdfMakerWorkspace searchable_pdf_maker(*workspace_tabs);
    nudglet::desktop::ShareCheckWorkspace share_check(*workspace_tabs);
    nudglet::desktop::UploadDoctorWorkspace upload_doctor(*workspace_tabs);
    nudglet::desktop::CsvRepairWorkspace csv_repair(*workspace_tabs);
    nudglet::desktop::CsvLocaleNormalizerWorkspace csv_locale_normalizer(*workspace_tabs);
    nudglet::desktop::JsonlRepairWorkspace jsonl_repair(*workspace_tabs);
    nudglet::desktop::ScrollCaptureStitcherWorkspace scroll_capture_stitcher(*workspace_tabs);
    nudglet::desktop::StackTraceOrganizerWorkspace stack_trace_organizer(*workspace_tabs);
    nudglet::desktop::SecretScannerWorkspace secret_scanner(*workspace_tabs);
    nudglet::desktop::SubmissionPackageValidatorWorkspace submission_package_validator(*workspace_tabs);
    nudglet::desktop::SubtitleRepairWorkspace subtitle_repair(*workspace_tabs);
    nudglet::desktop::UrlQueryInspectorWorkspace url_query_inspector(*workspace_tabs);
    nudglet::desktop::SubtitleSyncWorkspace subtitle_sync(*workspace_tabs);
    nudglet::desktop::TextCompareWorkspace text_compare(*workspace_tabs);
    nudglet::desktop::TextDiagnosticsWorkspace text_diagnostics(*workspace_tabs);
    nudglet::desktop::MarkdownRepairWorkspace markdown_repair(*workspace_tabs);
    nudglet::desktop::MarkdownAssetAuditorWorkspace markdown_asset_auditor(*workspace_tabs);
    nudglet::desktop::VerifiedFileSplitterWorkspace verified_file_splitter(*workspace_tabs);
    nudglet::desktop::VcfContactRepairWorkspace vcf_contact_repair(*workspace_tabs);
    nudglet::desktop::VideoFrameContactSheetWorkspace video_frame_contact_sheet(*workspace_tabs);
    nudglet::desktop::WatermarkStudioWorkspace watermark_studio(*workspace_tabs);
    nudglet::desktop::AuthorizedWatermarkCleanupWorkspace authorized_watermark_cleanup(*workspace_tabs);
    nudglet::desktop::WorkflowComposerWorkspace workflow_composer(*workspace_tabs);
    const auto open_capability = [workspace_tabs](std::string_view capability_id) {
        const auto* capability = nudglet::capabilities::find_capability(capability_id);
        if (capability == nullptr) return;
        const auto& descriptor = capability->descriptor;
        for (int index = 0; index < workspace_tabs->children(); ++index) {
            auto* tab = workspace_tabs->child(index);
            if (tab == nullptr || tab->label() == nullptr) continue;
            if (descriptor.name == tab->label()) {
                workspace_tabs->value(tab);
                return;
            }
        }
        const auto found = std::find_if(visible_capabilities.begin(), visible_capabilities.end(),
            [capability_id](const auto* item) { return item->descriptor.identifier == capability_id; });
        if (found == visible_capabilities.end()) return;
        if (workspace_tabs->children() > 0) workspace_tabs->value(workspace_tabs->child(0));
        capability_browser->value(static_cast<int>(std::distance(visible_capabilities.begin(), found)) + 1);
        capability_browser->make_visible(capability_browser->value());
        show_selected_capability();
    };
    nudglet::desktop::CommandPaletteWorkspace command_palette(*window, open_capability,
        [open_capability, &quick_capture_shelf](std::string_view capability_id,
                          const nudglet::desktop::PaletteContextInput& input) {
            open_capability(capability_id);
            if (capability_id == "nudglet.capability.098") {
                (void)quick_capture_shelf.accept_palette_input(input.items,
                                                              input.contains_file_references);
            }
        },
        [](int shortcut) {
            if (command_palette_button != nullptr) command_palette_button->shortcut(shortcut);
        });
    command_palette_button->shortcut(command_palette.shortcut_key());
    command_palette_button->callback(show_command_palette, &command_palette);
    if (workspace_tabs->children() > 0) workspace_tabs->value(workspace_tabs->child(0));
    // The dashboard is designed at 1280x1020, but it must stay complete on
    // smaller windows and displays. The tab area follows the window, every tab
    // page follows the tab area, and each page's main content widget absorbs
    // the size change so fixed-position labels are never left outside the
    // visible pane.
    normalize_tab_page_geometry(window);
    if (workspace_tabs->children() > 0) workspace_tabs->resizable(workspace_tabs->child(0));
    workspace_tabs->init_sizes();
    detail_resize_spacer->parent()->resizable(detail_resize_spacer);
    detail_resize_spacer->parent()->init_sizes();
    code_reader_result_display->parent()->resizable(code_reader_result_display);
    code_reader_result_display->parent()->init_sizes();
    code_builder_form_scroll->parent()->resizable(code_builder_form_scroll);
    code_builder_form_scroll->parent()->init_sizes();
    code_builder_result_display->parent()->resizable(code_builder_result_display);
    code_builder_result_display->parent()->init_sizes();
    code_builder_stderr_display->parent()->resizable(code_builder_stderr_display);
    code_builder_stderr_display->parent()->init_sizes();
    Fl_Group* builder_report_tabs = code_builder_result_display->parent()->parent();
    if (builder_report_tabs->children() > 0)
        builder_report_tabs->resizable(builder_report_tabs->child(0));
    builder_report_tabs->init_sizes();
    command_result_display->parent()->resizable(command_result_display);
    command_result_display->parent()->init_sizes();
    main_window->resizable(workspace_tabs);
    main_window->init_sizes();
    main_window->size_range(kMinimumDashboardWidth, kMinimumDashboardHeight);
    int screen_x = 0, screen_y = 0, screen_width = 0, screen_height = 0;
    Fl::screen_work_area(screen_x, screen_y, screen_width, screen_height);
    if (screen_width > 0 && screen_height > 0) {
        const int maximum_width = std::max(kMinimumDashboardWidth, screen_width - 40);
        const int maximum_height = std::max(kMinimumDashboardHeight, screen_height - 60);
        const int fitted_width = std::clamp(main_window->w(), kMinimumDashboardWidth, maximum_width);
        const int fitted_height = std::clamp(main_window->h(), kMinimumDashboardHeight, maximum_height);
        main_window->resize(std::max(screen_x, screen_x + (screen_width - fitted_width) / 2),
                            std::max(screen_y, screen_y + (screen_height - fitted_height) / 2),
                            fitted_width, fitted_height);
    }
    command_result_buffer = new Fl_Text_Buffer();
    code_reader_result_buffer = new Fl_Text_Buffer();
    code_builder_result_buffer = new Fl_Text_Buffer();
    code_builder_stderr_result_buffer = new Fl_Text_Buffer();
    command_result_display->buffer(command_result_buffer);
    code_reader_result_display->buffer(code_reader_result_buffer);
    code_builder_result_display->buffer(code_builder_result_buffer);
    code_builder_stderr_display->buffer(code_builder_stderr_result_buffer);
    command_result_display->wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);
    code_reader_result_display->wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);
    code_builder_result_display->wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);
    code_builder_stderr_display->wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);
    code_reader_selection_display->readonly(1);
    code_reader_include_export_payload->value(0);
    code_builder_sheet_preview->readonly(1);
    code_builder_wifi_password->type(FL_SECRET_INPUT);
    code_builder_text_value->maximum_size(static_cast<int>(
        nudglet::diagnostics::kQrBarcodeBuilderMaximumPayloadBytes));
    code_builder_url_value->maximum_size(static_cast<int>(
        nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_contact_formatted_name->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_contact_family_name->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_contact_given_name->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_contact_additional_name->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_contact_prefix->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_contact_suffix->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_contact_organization->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_contact_url->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_contact_phones->maximum_size(static_cast<int>(
        nudglet::diagnostics::kQrBarcodeBuilderMaximumContactItems *
        (nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes + 1U)));
    code_builder_contact_emails->maximum_size(static_cast<int>(
        nudglet::diagnostics::kQrBarcodeBuilderMaximumContactItems *
        (nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes + 1U)));
    code_builder_wifi_ssid->maximum_size(32);
    code_builder_wifi_password->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_event_timestamp->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_event_uid->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_event_start->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_event_end->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_event_summary->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_event_location->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_event_description->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    code_builder_product_identifier->maximum_size(static_cast<int>(nudglet::diagnostics::kQrBarcodeBuilderMaximumFieldBytes));
    command_arguments_input->value("[\"--help\"]");
    main_window->color(fl_rgb_color(247U, 246U, 242U));
    brand_box->labelcolor(fl_rgb_color(43U, 70U, 83U));
    brand_box->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    intro_box->labelcolor(fl_rgb_color(100U, 108U, 110U));
    detail_title->labelcolor(fl_rgb_color(43U, 70U, 83U));
    detail_title->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    detail_category->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE);
    detail_state->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE);
    detail_description->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    detail_inputs->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    detail_outputs->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    detail_permissions->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    search_input->align(FL_ALIGN_TOP_LEFT);
    search_input->vertical_label_margin(2);
    search_input->tooltip("Filter the capability list by name, description, or keyword.");
    category_choice->align(FL_ALIGN_TOP_LEFT);
    category_choice->vertical_label_margin(2);
    category_choice->tooltip("Show one capability category at a time.");
    capability_browser->type(FL_HOLD_BROWSER);
    capability_browser->has_scrollbar(Fl_Browser::VERTICAL);
    capability_browser->linespacing(2);
    capability_browser->tooltip("Capability list. Use the arrow keys to move, Enter or a click to open details.");
    workspace_tabs->tooltip("Workspace tabs. Use the arrow keys while the tab strip has focus.");
    command_palette_button->tooltip("Open the command palette to jump to a capability.");
    copy_id_button->tooltip("Copy the selected capability identifier.");
    command_arguments_input->align(FL_ALIGN_TOP_LEFT);
    command_arguments_input->tooltip("JSON array of CLI arguments, for example [\"file\", \"identify\", \"report.pdf\"].");
    code_builder_intro->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    code_builder_text_help->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE);
    code_builder_url_help->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE);
    code_builder_product_help->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    code_builder_privacy_note->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    code_builder_status->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE);
    code_reader_status->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    status_box->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE);
    code_reader_selection_display->align(FL_ALIGN_TOP_LEFT);
    code_reader_selection_display->tooltip("Files and screen captures selected for the next local scan.");
    code_reader_result_display->tooltip("JSON results from the local scan. Use the scrollbars to read long output.");
    code_builder_result_display->tooltip("JSON output from the local builder.");
    code_builder_stderr_display->tooltip("Standard error from the local builder.");
    command_result_display->tooltip("Output from the local CLI operation.");
    code_builder_sheet_preview->tooltip("Queued payload summaries. Payload values are not shown.");
    for (const auto category : categories) {
        category_choice->add(std::string(nudglet::capabilities::to_string(category)).c_str());
    }
    category_choice->insert(0, "All categories", 0, nullptr, nullptr, 0);
    category_choice->value(0);
    code_builder_payload_type->add("Text");
    code_builder_payload_type->add("URL");
    code_builder_payload_type->add("Contact card");
    code_builder_payload_type->add("Wi-Fi");
    code_builder_payload_type->add("UTC calendar event");
    code_builder_payload_type->add("Product identifier");
    code_builder_payload_type->value(0);
    for (const char* level : {"L", "M", "Q", "H"}) code_builder_correction->add(level);
    code_builder_correction->value(1);
    code_builder_wifi_authentication->add("Open (no password)");
    code_builder_wifi_authentication->add("WPA/WPA2");
    code_builder_wifi_authentication->add("WEP");
    code_builder_wifi_authentication->value(1);
    for (int value = 1; value <= 16; ++value) {
        const auto label = std::to_string(value);
        code_builder_sheet_columns->add(label.c_str());
        code_builder_sheet_rows->add(label.c_str());
    }
    code_builder_sheet_columns->value(2);
    code_builder_sheet_rows->value(4);
    search_input->when(FL_WHEN_CHANGED);
    search_input->callback(search_changed);
    category_choice->callback(category_changed);
    capability_browser->callback(browser_changed);
    copy_id_button->callback(copy_selected_id);
    code_builder_payload_type->callback(payload_type_changed);
    code_builder_wifi_authentication->callback(wifi_authentication_changed);
    code_builder_add_to_sheet_button->callback(add_builder_payload_to_sheet);
    code_builder_clear_sheet_button->callback(clear_builder_sheet);
    code_builder_single_button->callback(create_single_builder_svg);
    code_builder_sheet_button->callback(create_builder_sheet_svg);
    code_builder_cancel_button->callback(cancel_code_builder);
    code_reader_choose_button->callback(choose_code_reader_images);
    code_reader_clear_button->callback(clear_code_reader_images);
    code_reader_screen_capture_button->callback(start_code_reader_capture_prompt);
    code_reader_scan_button->callback(scan_code_reader_images);
    code_reader_cancel_button->callback(cancel_code_reader);
    code_reader_copy_button->callback(copy_code_reader_results);
    code_reader_export_button->callback(export_code_reader_results);
    run_command_button->callback(run_local_command);
    cancel_command_button->callback(cancel_local_command);
    window->callback(close_application);
    payload_type_changed(nullptr, nullptr);
    wifi_authentication_changed(nullptr, nullptr);
    refresh_builder_queue();
    refresh_capabilities();
    refresh_code_reader_selection();
    window->show();
    search_input->take_focus();
    const int result = Fl::run();
    operation_cancellation.request_stop();
    if (operation_thread.joinable()) operation_thread.join();
    selected_code_reader_capture.reset();
    code_reader_capture_image.reset();
    code_reader_capture_backend.reset();
    delete code_reader_region_window;
    code_reader_region_window = nullptr;
    code_reader_region_canvas = nullptr;
    delete code_reader_capture_prompt;
    code_reader_capture_prompt = nullptr;
    delete command_result_buffer;
    delete code_reader_result_buffer;
    delete code_builder_result_buffer;
    delete code_builder_stderr_result_buffer;
    return result;
}
