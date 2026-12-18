// SPDX-License-Identifier: GPL-3.0-only
#include "exif_timestamp_corrector_command.h"

#include "nudglet/diagnostics/exif_timestamp_corrector.h"

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace {

using json = nlohmann::json;
using namespace nudglet::diagnostics;

struct OutputPlan {
    std::vector<std::optional<std::filesystem::path>> paths;
    std::optional<std::filesystem::path> directory;
};

struct WriteFailure {
    std::filesystem::path path;
    std::string message;
};

[[nodiscard]] std::filesystem::path path_from_utf8(const std::string& value) {
    return std::filesystem::u8path(value);
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& value) {
    const auto encoded = value.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] std::optional<std::vector<std::byte>> read_image(const std::filesystem::path& path,
                                                               std::size_t bytes_already_read,
                                                               std::string& failure) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        failure = "The input file could not be inspected: " + ec.message();
        return std::nullopt;
    }
    if (size == 0U || size > kExifTimestampCorrectorMaximumImageBytes) {
        failure = "The input is empty or exceeds the 32 MiB image bound.";
        return std::nullopt;
    }
    if (bytes_already_read > kExifTimestampCorrectorMaximumBatchBytes ||
        size > kExifTimestampCorrectorMaximumBatchBytes - bytes_already_read) {
        failure = "The selected images exceed the 256 MiB aggregate batch bound.";
        return std::nullopt;
    }
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        failure = "The input file could not be opened for reading.";
        return std::nullopt;
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!stream || static_cast<std::size_t>(stream.gcount()) != bytes.size()) {
        failure = "The input file changed or could not be read completely.";
        return std::nullopt;
    }
    char extra{};
    if (stream.get(extra) || !stream.eof() || stream.bad()) {
        failure = "The input file changed while it was being read; its complete size could not be confirmed.";
        return std::nullopt;
    }
    return bytes;
}

[[nodiscard]] std::string indexed_output_name(std::size_t index, std::string_view extension) {
    // Inputs are numbered rather than named from user-controlled basenames. This is stable for
    // the same ordered input list and remains unique across case-insensitive filesystems.
    std::string name{"image-"};
    if (index < 10U) name.push_back('0');
    if (index < 100U) name.push_back('0');
    name += std::to_string(index);
    name += extension;
    return name;
}

[[nodiscard]] std::optional<nudglet::OperationError>
make_output_plan(const std::vector<std::string>& input_paths,
                 const std::optional<std::string>& output_path,
                 const std::optional<std::string>& output_directory,
                 bool write_requested, OutputPlan& plan) {
    plan.paths.resize(input_paths.size());
    if (!output_path && !output_directory) return std::nullopt;

    std::error_code ec;
    if (output_path) {
        if (input_paths.size() != 1U) {
            return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                           "--output supports exactly one input; use --output-dir for a batch."};
        }
        auto destination = path_from_utf8(*output_path);
        if (destination.empty() || destination.filename().empty()) {
            return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                           "The output path must name a file."};
        }
        const auto parent = destination.has_parent_path() ? destination.parent_path()
                                                          : std::filesystem::current_path(ec);
        if (ec) {
            return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                           "The output parent directory could not be resolved: " + ec.message()};
        }
        if (write_requested) {
            const auto canonical_parent = std::filesystem::canonical(parent, ec);
            if (ec || !std::filesystem::is_directory(canonical_parent, ec) || ec) {
                return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                               "The output parent must be an existing directory."};
            }
            destination = canonical_parent / destination.filename();
        } else {
            destination = std::filesystem::absolute(destination, ec).lexically_normal();
            if (ec) {
                return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                               "The output path could not be resolved: " + ec.message()};
            }
        }
        plan.paths.front() = std::move(destination);
        return std::nullopt;
    }

    auto directory = path_from_utf8(*output_directory);
    if (directory.empty()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "The output directory path cannot be empty."};
    }
    if (write_requested) {
        directory = std::filesystem::canonical(directory, ec);
        if (ec || !std::filesystem::is_directory(directory, ec) || ec) {
            return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                           "--output-dir must name an existing directory when --write is used."};
        }
    } else {
        directory = std::filesystem::absolute(directory, ec).lexically_normal();
        if (ec) {
            return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                           "The output directory could not be resolved: " + ec.message()};
        }
    }
    plan.directory = std::move(directory);
    return std::nullopt;
}

[[nodiscard]] std::optional<nudglet::OperationError>
apply_detected_output_names(const ExifTimestampBatchReport& batch, OutputPlan& plan) {
    if (!plan.directory) return std::nullopt;
    if (batch.images.size() != plan.paths.size()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                                       "The batch result count does not match the planned outputs."};
    }
    for (std::size_t index = 0U; index < batch.images.size(); ++index) {
        const auto extension = file_extension(batch.images[index].format);
        if (batch.images[index].format == ExifTimestampImageFormat::unknown) {
            if (batch.images[index].status == ExifTimestampImageStatus::corrected) {
                return nudglet::OperationError{nudglet::OperationErrorCode::unsupported,
                                               "A corrected image has no supported container format for a safe output name."};
            }
        }
        plan.paths[index] = *plan.directory / indexed_output_name(index + 1U, extension);
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<nudglet::OperationError>
preflight_outputs(const ExifTimestampBatchReport& batch, const OutputPlan& plan) {
    if (batch.images.size() != plan.paths.size()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                                       "The batch result count does not match the planned outputs."};
    }
    std::set<std::string> destinations;
    for (std::size_t index = 0U; index < batch.images.size(); ++index) {
        if (batch.images[index].status != ExifTimestampImageStatus::corrected) continue;
        if (!plan.paths[index]) {
            return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                           "A corrected image has no explicit output destination."};
        }
        const auto& path = *plan.paths[index];
        const auto encoded = path_to_utf8(path.lexically_normal());
        if (!destinations.insert(encoded).second) {
            return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                           "Two corrected images resolve to the same output path."};
        }

        std::error_code ec;
        const auto status = std::filesystem::symlink_status(path, ec);
        if (ec == std::errc::no_such_file_or_directory) ec.clear();
        if (ec) {
            return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                           "An output destination could not be inspected: " + ec.message()};
        }
        if (status.type() != std::filesystem::file_type::not_found) {
            return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                           "An output destination already exists; no batch outputs were written: " +
                                               path_to_utf8(path)};
        }
    }
    return std::nullopt;
}

[[nodiscard]] json serialize_change(const ExifTimestampChangeRecord& change) {
    return {{"field", std::string(change.field)},
            {"timestamp_byte_offset", change.timestamp_byte_offset},
            {"before_timestamp", change.before_timestamp},
            {"after_timestamp", change.after_timestamp},
            {"offset_byte_offset", change.offset_byte_offset ? json(*change.offset_byte_offset) : json(nullptr)},
            {"before_offset", change.before_offset ? json(*change.before_offset) : json(nullptr)},
            {"after_offset", change.after_offset ? json(*change.after_offset) : json(nullptr)},
            {"source_offset_minutes", change.source_offset_minutes},
            {"target_offset_minutes", change.target_offset_minutes}};
}

[[nodiscard]] json serialize_image(const ExifTimestampImageReport& report, std::string_view input_path,
                                   const std::optional<std::filesystem::path>& output_path,
                                   bool write_requested, bool output_written) {
    json changes = json::array();
    for (const auto& change : report.changes) changes.push_back(serialize_change(change));
    return {{"input_path", std::string(input_path)},
            {"output_path", output_path ? json(path_to_utf8(*output_path)) : json(nullptr)},
            {"write_requested", write_requested},
            {"output_written", output_written},
            {"format", to_string(report.format)},
            {"status", to_string(report.status)},
            {"input_bytes", report.input_bytes},
            {"output_bytes", report.output_bytes},
            {"changed_timestamp_count", report.changed_timestamp_count},
            {"error", report.error.empty() ? json(nullptr) : json(report.error)},
            {"source_sha256", report.source_sha256.empty() ? json(nullptr) : json(report.source_sha256)},
            {"corrected_sha256", report.corrected_sha256.empty() ? json(nullptr) : json(report.corrected_sha256)},
            {"unrelated_bytes_preserved", report.unrelated_bytes_preserved},
            {"corrected_values_verified", report.corrected_values_verified},
            {"changes", std::move(changes)}};
}

[[nodiscard]] json serialize_batch(const ExifTimestampBatchReport& batch,
                                   const std::vector<std::string>& input_paths,
                                   const OutputPlan& output_plan,
                                   const std::vector<bool>& output_written,
                                   bool write_requested,
                                   const std::vector<std::filesystem::path>& created_outputs,
                                   const std::optional<WriteFailure>& write_failure,
                                   const std::optional<nudglet::OperationError>& output_preflight_failure = std::nullopt) {
    json images = json::array();
    for (std::size_t index = 0U; index < batch.images.size(); ++index) {
        images.push_back(serialize_image(batch.images[index], input_paths[index], output_plan.paths[index],
                                         write_requested, output_written[index]));
    }
    json created = json::array();
    for (const auto& path : created_outputs) created.push_back(path_to_utf8(path));
    json failure = nullptr;
    if (write_failure) {
        failure = {{"path", path_to_utf8(write_failure->path)},
                   {"message", write_failure->message},
                   {"destination_may_exist_unverified", true}};
    }
    json preflight_failure = nullptr;
    if (output_preflight_failure) {
        preflight_failure = {{"code", nudglet::to_string(output_preflight_failure->code)},
                             {"message", output_preflight_failure->message}};
    }
    return {{"schema_version", 1},
            {"write_requested", write_requested},
            {"corrected_count", batch.corrected_count},
            {"unchanged_count", batch.unchanged_count},
            {"failed_count", batch.failed_count},
            {"cancelled_count", batch.cancelled_count},
            {"created_outputs", std::move(created)},
            {"output_preflight_error", std::move(preflight_failure)},
            {"partial_write_failure", std::move(failure)},
            {"images", std::move(images)}};
}

void print_error(const nudglet::OperationError& failure, bool json_output, int& exit_code) {
    if (json_output) {
        std::cout << json{{"error", failure.message}, {"code", nudglet::to_string(failure.code)}}.dump(2) << '\n';
    } else {
        std::cerr << "EXIF timestamp correction failed: " << failure.message << '\n';
    }
    exit_code = failure.code == nudglet::OperationErrorCode::cancelled ? 130 : 2;
}

struct ExifTimestampCorrectorCliState {
    std::vector<std::string> input_paths;
    std::optional<std::string> output_path;
    std::optional<std::string> output_directory;
    std::optional<int> source_offset_minutes;
    std::optional<int> target_offset_minutes;
    int source_dst_minutes{};
    int target_dst_minutes{};
    std::int64_t camera_drift_seconds{};
    std::int64_t correction_seconds{};
    std::int64_t date_correction_days{};
    bool write_output{};
    bool json_output{};
};

} // namespace

void register_exif_timestamp_corrector_command(CLI::App* image_app, int& operation_exit_code) {
    auto* command = image_app->add_subcommand(
        "exif-timestamp-correct",
        "Preview or explicitly write bounded JPEG, TIFF, PNG eXIf, or WebP EXIF date and timezone corrections.");
    // CLI11 stores references to these targets, so the state must outlive this registration function.
    auto state = std::make_shared<ExifTimestampCorrectorCliState>();
    command->add_option("input", state->input_paths,
                        "One or more local JPEG, TIFF, PNG, or WebP images (up to 256 files, 32 MiB each and 256 MiB total).")
        ->required()->expected(1, -1);
    command->add_option("--output", state->output_path,
                        "Destination file for exactly one input. Existing paths are refused.");
    command->add_option("--output-dir", state->output_directory,
                        "Existing destination directory for no-overwrite batch writes; detected container formats determine each extension.");
    command->add_option("--source-offset-minutes", state->source_offset_minutes,
                        "Explicit source UTC offset used only when an EXIF OffsetTime tag is absent.")
        ->check(CLI::Range(-1439, 1439));
    command->add_option("--target-offset-minutes", state->target_offset_minutes,
                        "Target UTC offset. Requires the corresponding existing EXIF OffsetTime tag.")
        ->check(CLI::Range(-1439, 1439));
    command->add_option("--source-dst-minutes", state->source_dst_minutes,
                        "Explicit additional minutes applied to the source UTC offset.")
        ->check(CLI::Range(-1439, 1439));
    command->add_option("--target-dst-minutes", state->target_dst_minutes,
                        "Explicit additional minutes applied to the requested target UTC offset.")
        ->check(CLI::Range(-1439, 1439));
    command->add_option("--camera-drift-seconds", state->camera_drift_seconds,
                        "Camera clock drift; a positive value means the clock ran fast and is subtracted.");
    command->add_option("--correction-seconds", state->correction_seconds,
                        "Signed elapsed-time correction applied after camera drift.");
    command->add_option("--date-days", state->date_correction_days,
                        "Signed 24-hour date correction applied after elapsed-time corrections.");
    command->add_flag("--write", state->write_output,
                      "Write corrected copies after preview. Requires --output for one input or --output-dir for a batch.");
    command->add_flag("--json", state->json_output, "Write the complete batch report as JSON.");
    command->callback([state, &operation_exit_code]() {
        auto& input_paths = state->input_paths;
        auto& output_path = state->output_path;
        auto& output_directory = state->output_directory;
        auto& source_offset_minutes = state->source_offset_minutes;
        auto& target_offset_minutes = state->target_offset_minutes;
        auto& source_dst_minutes = state->source_dst_minutes;
        auto& target_dst_minutes = state->target_dst_minutes;
        auto& camera_drift_seconds = state->camera_drift_seconds;
        auto& correction_seconds = state->correction_seconds;
        auto& date_correction_days = state->date_correction_days;
        auto& write_output = state->write_output;
        auto& json_output = state->json_output;
        operation_exit_code = 0;
        if (input_paths.empty() || input_paths.size() > kExifTimestampCorrectorMaximumBatchItems) {
            print_error({nudglet::OperationErrorCode::invalid_input,
                         "Select between 1 and 256 supported image files."}, json_output, operation_exit_code);
            return;
        }
        if (output_path && output_directory) {
            print_error({nudglet::OperationErrorCode::invalid_input,
                         "Choose either --output or --output-dir, not both."}, json_output, operation_exit_code);
            return;
        }
        if (write_output && !output_path && !output_directory) {
            print_error({nudglet::OperationErrorCode::invalid_input,
                         "--write requires an explicit --output path or --output-dir."},
                        json_output, operation_exit_code);
            return;
        }
        if (output_path && input_paths.size() != 1U) {
            print_error({nudglet::OperationErrorCode::invalid_input,
                         "--output supports exactly one input; use --output-dir for a batch."},
                        json_output, operation_exit_code);
            return;
        }

        OutputPlan output_plan;
        if (const auto failure = make_output_plan(input_paths, output_path, output_directory,
                                                  write_output, output_plan)) {
            print_error(*failure, json_output, operation_exit_code);
            return;
        }

        std::vector<ExifTimestampImageInput> images;
        images.reserve(input_paths.size());
        std::size_t aggregate_bytes{};
        for (const auto& input_path : input_paths) {
            std::string read_failure;
            auto bytes = read_image(path_from_utf8(input_path), aggregate_bytes, read_failure);
            if (!bytes) {
                print_error({nudglet::OperationErrorCode::io_error,
                             "Input " + input_path + ": " + read_failure}, json_output, operation_exit_code);
                return;
            }
            aggregate_bytes += bytes->size();
            images.push_back({input_path, std::move(*bytes)});
        }

        ExifTimestampCorrectionOptions options;
        options.source_timezone_offset_minutes = source_offset_minutes;
        options.target_timezone_offset_minutes = target_offset_minutes;
        options.source_daylight_saving_adjustment_minutes = source_dst_minutes;
        options.target_daylight_saving_adjustment_minutes = target_dst_minutes;
        options.camera_clock_drift_seconds = camera_drift_seconds;
        options.correction_seconds = correction_seconds;
        options.date_correction_days = date_correction_days;
        const auto batch_result = correct_exif_timestamps_batch(images, options);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&batch_result)) {
            print_error(*failure, json_output, operation_exit_code);
            return;
        }
        const auto& batch = std::get<ExifTimestampBatchReport>(batch_result);

        std::optional<nudglet::OperationError> output_preflight_failure;
        output_preflight_failure = apply_detected_output_names(batch, output_plan);
        if (write_output && !output_preflight_failure)
            output_preflight_failure = preflight_outputs(batch, output_plan);

        std::vector<bool> output_written(batch.images.size(), false);
        std::vector<std::filesystem::path> created_outputs;
        std::optional<WriteFailure> write_failure;
        if (write_output && !output_preflight_failure) {
            for (std::size_t index = 0U; index < batch.images.size(); ++index) {
                const auto& report = batch.images[index];
                if (report.status != ExifTimestampImageStatus::corrected) continue;
                const auto& destination = *output_plan.paths[index];
                const auto written = write_exif_timestamp_output_no_overwrite(report, destination);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&written)) {
                    write_failure = WriteFailure{destination, failure->message};
                    break;
                }
                if (!std::get<bool>(written)) {
                    write_failure = WriteFailure{destination, "The output writer did not confirm the created file."};
                    break;
                }
                output_written[index] = true;
                created_outputs.push_back(destination);
            }
        }

        if (json_output) {
            std::cout << serialize_batch(batch, input_paths, output_plan, output_written,
                                         write_output, created_outputs, write_failure,
                                         output_preflight_failure).dump(2) << '\n';
        } else {
            std::cout << "Processed " << batch.images.size() << " image(s): " << batch.corrected_count
                      << " corrected, " << batch.unchanged_count << " unchanged, " << batch.failed_count
                      << " failed, " << batch.cancelled_count << " cancelled.\n";
            for (std::size_t index = 0U; index < batch.images.size(); ++index) {
                const auto& report = batch.images[index];
                std::cout << input_paths[index] << ": " << to_string(report.status) << "; "
                          << to_string(report.format) << "; "
                          << report.changed_timestamp_count << " timestamp record(s) changed";
                if (output_written[index]) {
                    std::cout << "; created " << path_to_utf8(*output_plan.paths[index]);
                } else if (report.status == ExifTimestampImageStatus::corrected && output_plan.paths[index]) {
                    std::cout << "; preview only, pass --write to create "
                              << path_to_utf8(*output_plan.paths[index]);
                } else if (report.status == ExifTimestampImageStatus::unchanged && write_output) {
                    std::cout << "; no output created because the image is unchanged";
                }
                if (!report.error.empty()) std::cout << "; " << report.error;
                std::cout << '\n';
                for (const auto& change : report.changes) {
                    std::cout << "  " << change.field << ": " << change.before_timestamp << " -> "
                              << change.after_timestamp;
                    if (change.before_offset && change.after_offset) {
                        std::cout << " (" << *change.before_offset << " -> " << *change.after_offset << ')';
                    }
                    std::cout << '\n';
                }
            }
            if (write_failure) {
                std::cerr << "Batch writing stopped at " << path_to_utf8(write_failure->path) << ": "
                          << write_failure->message << ". Successfully created " << created_outputs.size()
                          << " output(s) before this failure; the failing destination may exist without a verified result.";
                if (!created_outputs.empty()) {
                    std::cerr << " Created outputs:";
                    for (const auto& path : created_outputs) std::cerr << " " << path_to_utf8(path);
                }
                std::cerr << '\n';
            }
            if (output_preflight_failure) {
                std::cerr << "No batch outputs were written: " << output_preflight_failure->message << '\n';
            }
        }

        if (output_preflight_failure || write_failure || batch.failed_count != 0U || batch.cancelled_count != 0U) {
            operation_exit_code = batch.cancelled_count != 0U ? 130 : 2;
        }
    });
}
