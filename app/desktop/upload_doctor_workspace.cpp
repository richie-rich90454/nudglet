// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "upload_doctor_workspace.h"

#include "nudglet/diagnostics/upload_doctor.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>
#include <FL/fl_draw.H>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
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

namespace nudglet::desktop {
namespace {

namespace upload = nudglet::diagnostics;
using Json = nlohmann::json;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumManifestBytes = 4U << 20U;
constexpr std::size_t kMaximumPathBytes = 4U << 10U;
constexpr std::size_t kReviewRowsPerPage = 24U;
constexpr std::size_t kMaximumDetailBytes = 16U << 10U;

enum class Action { open_manifest, choose_file, evaluate, cancel, clear, save_copy, view_changed, selection_changed, previous_page, next_page };
enum class ReviewView { issues, evidence, corrections };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct ParsedManifest {
    upload::UploadDoctorProfile profile;
    upload::UploadDoctorFacts facts;
};

struct Completion {
    std::optional<upload::UploadDoctorReport> report;
    std::optional<upload::UploadDoctorExtensionCopyPlan> extension_copy_plan;
    std::optional<nudglet::OperationError> error;
    std::string evidence_source;
    std::string copy_bytes;
};

struct ReviewEntry {
    std::string title;
    std::string detail;
    std::optional<std::size_t> extension_proposal_index;
};

struct FileReadResult {
    std::string bytes;
    std::string error;
    nudglet::OperationErrorCode code{nudglet::OperationErrorCode::io_error};
};

struct ParseCancelled final {};

void wipe_sensitive_bytes(std::string& bytes) noexcept {
    volatile char* cursor = bytes.empty() ? nullptr : bytes.data();
    for (std::size_t index = 0U; index < bytes.size(); ++index) cursor[index] = '\0';
    bytes.clear();
}

class SensitiveStringGuard final {
public:
    explicit SensitiveStringGuard(std::string& value) noexcept : value_(&value) {}
    ~SensitiveStringGuard() { if (value_ != nullptr) wipe_sensitive_bytes(*value_); }
    SensitiveStringGuard(const SensitiveStringGuard&) = delete;
    SensitiveStringGuard& operator=(const SensitiveStringGuard&) = delete;
private:
    std::string* value_{};
};

[[nodiscard]] bool normalized_extension(std::string_view value, std::string& output) {
    if (value.starts_with('.')) value.remove_prefix(1U);
    if (value.empty() || value.size() > 16U) return false;
    output.clear();
    output.reserve(value.size());
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9'))) return false;
        output.push_back(static_cast<char>(byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte));
    }
    return true;
}

[[nodiscard]] std::string safe_display(std::string_view text) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 16U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA0", "\\u2060"}, {"\xE2\x81\xA6", "\\u2066"},
        {"\xE2\x81\xA7", "\\u2067"}, {"\xE2\x81\xA8", "\\u2068"},
        {"\xE2\x81\xA9", "\\u2069"}, {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string output;
    output.reserve(std::min(text.size(), kMaximumDetailBytes));
    for (std::size_t index = 0U; index < text.size();) {
        bool replaced = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (text.size() - index >= sequence.size() && text.substr(index, sequence.size()) == sequence) {
                output.append(replacement);
                index += sequence.size();
                replaced = true;
                break;
            }
        }
        if (replaced) continue;
        const auto byte = static_cast<unsigned char>(text[index]);
        if ((byte < 0x20U && byte != '\n' && byte != '\r' && byte != '\t') || byte == 0x7FU) {
            output.append("\\x");
            output.push_back(digits[(byte >> 4U) & 0x0FU]);
            output.push_back(digits[byte & 0x0FU]);
        } else {
            output.push_back(static_cast<char>(byte));
        }
        ++index;
        if (output.size() >= kMaximumDetailBytes) {
            output.resize(kMaximumDetailBytes);
            output.append("\n[Display shortened at the 16 KiB limit.]");
            break;
        }
    }
    return output;
}

[[nodiscard]] std::optional<upload::UploadObservationState> parse_state(const Json& object) {
    if (!object.is_object() || !object.contains("state") || !object["state"].is_string()) return std::nullopt;
    const auto state = object["state"].get<std::string>();
    if (state == "observed") return upload::UploadObservationState::observed;
    if (state == "partial") return upload::UploadObservationState::partial;
    if (state == "unavailable") return upload::UploadObservationState::unavailable;
    if (state == "failed") return upload::UploadObservationState::failed;
    return std::nullopt;
}

template <typename T, typename ParseValue>
[[nodiscard]] bool set_observation(const Json& facts, const char* key,
                                   upload::UploadObservation<T>& observation,
                                   ParseValue parse_value) {
    if (!facts.contains(key)) return true;
    const auto& object = facts[key];
    const auto state = parse_state(object);
    if (!state) return false;
    observation.state = *state;
    if (*state == upload::UploadObservationState::observed || *state == upload::UploadObservationState::partial) {
        if (!object.contains("value")) return false;
        auto value = parse_value(object["value"]);
        if (!value) return false;
        observation.value = std::move(*value);
    } else if (object.contains("value")) {
        return false;
    }
    return true;
}

[[nodiscard]] std::optional<std::uint64_t> parse_u64(const Json& value) {
    if (!value.is_number_unsigned()) return std::nullopt;
    return value.get<std::uint64_t>();
}

[[nodiscard]] std::optional<std::uint32_t> parse_u32(const Json& value) {
    const auto parsed = parse_u64(value);
    if (!parsed || *parsed > std::numeric_limits<std::uint32_t>::max()) return std::nullopt;
    return static_cast<std::uint32_t>(*parsed);
}

[[nodiscard]] std::optional<std::string> parse_evidence_text(const Json& value) {
    if (!value.is_string() || value.get_ref<const std::string&>().size() > upload::kUploadDoctorMaximumEvidenceBytes)
        return std::nullopt;
    return value.get<std::string>();
}

[[nodiscard]] std::optional<upload::UploadFileSignature> parse_signature(std::string_view value) {
    if (value == "pdf") return upload::UploadFileSignature::pdf;
    if (value == "jpeg") return upload::UploadFileSignature::jpeg;
    if (value == "png") return upload::UploadFileSignature::png;
    if (value == "tiff") return upload::UploadFileSignature::tiff;
    if (value == "office_zip") return upload::UploadFileSignature::office_zip;
    if (value == "plain_text") return upload::UploadFileSignature::plain_text;
    if (value == "unknown") return upload::UploadFileSignature::unknown;
    return std::nullopt;
}

[[nodiscard]] std::optional<upload::UploadStructuralValidity> parse_validity(const Json& value) {
    if (!value.is_string()) return std::nullopt;
    const auto text = value.get<std::string>();
    if (text == "valid") return upload::UploadStructuralValidity::valid;
    if (text == "invalid") return upload::UploadStructuralValidity::invalid;
    if (text == "incomplete") return upload::UploadStructuralValidity::incomplete;
    return std::nullopt;
}

[[nodiscard]] bool parse_string_list(const Json& object, const char* key, std::vector<std::string>& output) {
    if (!object.contains(key)) return true;
    const auto& value = object[key];
    if (!value.is_array() || value.size() > upload::kUploadDoctorMaximumProfileEntries) return false;
    output.reserve(value.size());
    for (const auto& item : value) {
        if (!item.is_string() || item.get_ref<const std::string&>().size() > upload::kUploadDoctorMaximumIdBytes)
            return false;
        output.push_back(item.get<std::string>());
    }
    return true;
}

[[nodiscard]] bool parse_optional_u64(const Json& object, const char* key,
                                      std::optional<std::uint64_t>& output) {
    if (!object.contains(key)) return true;
    output = parse_u64(object[key]);
    return output.has_value();
}

[[nodiscard]] bool parse_optional_u32(const Json& object, const char* key,
                                      std::optional<std::uint32_t>& output) {
    if (!object.contains(key)) return true;
    output = parse_u32(object[key]);
    return output.has_value();
}

[[nodiscard]] bool parse_optional_bool(const Json& object, const char* key, bool& output) {
    if (!object.contains(key)) return true;
    if (!object[key].is_boolean()) return false;
    output = object[key].get<bool>();
    return true;
}

[[nodiscard]] std::optional<ParsedManifest> parse_manifest(std::string_view source,
                                                            std::stop_token cancellation,
                                                            std::string& error,
                                                            bool require_caller_facts) {
    if (source.empty()) {
        error = require_caller_facts ? "Enter or open a profile and caller-evidence manifest first."
                                     : "Enter or open a profile manifest before inspecting a local file.";
        return std::nullopt;
    }
    if (source.size() > kMaximumManifestBytes) {
        error = "Manifest exceeds the 4 MiB desktop input limit.";
        return std::nullopt;
    }
    Json manifest;
    try {
        manifest = Json::parse(source.begin(), source.end(), [cancellation](int, Json::parse_event_t, Json&) {
            if (cancellation.stop_requested()) throw ParseCancelled{};
            return true;
        }, false);
    } catch (const ParseCancelled&) {
        error = "Manifest parsing was cancelled.";
        return std::nullopt;
    } catch (const std::exception&) {
        error = "Manifest parsing stopped after an input error.";
        return std::nullopt;
    }
    if (cancellation.stop_requested()) {
        error = "Manifest parsing was cancelled.";
        return std::nullopt;
    }
    if (manifest.is_discarded() || !manifest.is_object() || !manifest.contains("profile") ||
        !manifest["profile"].is_object() ||
        (manifest.contains("facts") && !manifest["facts"].is_object()) ||
        (require_caller_facts && !manifest.contains("facts"))) {
        error = require_caller_facts ? "Manifest must contain profile and facts objects."
                                     : "Manifest must contain a profile object and, when present, a facts object.";
        return std::nullopt;
    }

    ParsedManifest parsed;
    const auto& profile_json = manifest["profile"];
    auto& profile = parsed.profile;
    if (!profile_json.contains("profile_id") || !profile_json["profile_id"].is_string() ||
        profile_json["profile_id"].get_ref<const std::string&>().size() > upload::kUploadDoctorMaximumIdBytes) {
        error = "Profile requires a profile_id string no longer than 64 bytes.";
        return std::nullopt;
    }
    profile.profile_id = profile_json["profile_id"].get<std::string>();
    if (!parse_string_list(profile_json, "allowed_extensions", profile.allowed_extensions) ||
        !parse_string_list(profile_json, "allowed_pdf_versions", profile.allowed_pdf_versions)) {
        error = "Profile extension and PDF-version lists must be bounded string arrays.";
        return std::nullopt;
    }
    if (profile_json.contains("allowed_signatures")) {
        const auto& signatures = profile_json["allowed_signatures"];
        if (!signatures.is_array() || signatures.size() > upload::kUploadDoctorMaximumProfileEntries) {
            error = "allowed_signatures must be a bounded array.";
            return std::nullopt;
        }
        for (const auto& item : signatures) {
            if (!item.is_string()) {
                error = "Signature names must be strings.";
                return std::nullopt;
            }
            const auto signature = parse_signature(item.get<std::string>());
            if (!signature) {
                error = "Unknown upload signature name.";
                return std::nullopt;
            }
            profile.allowed_signatures.push_back(*signature);
        }
    }
    if (!parse_optional_u64(profile_json, "minimum_file_size_bytes", profile.minimum_file_size_bytes) ||
        !parse_optional_u64(profile_json, "maximum_file_size_bytes", profile.maximum_file_size_bytes) ||
        !parse_optional_u32(profile_json, "minimum_page_count", profile.minimum_page_count) ||
        !parse_optional_u32(profile_json, "maximum_page_count", profile.maximum_page_count) ||
        !parse_optional_u32(profile_json, "maximum_unembedded_fonts", profile.maximum_unembedded_fonts) ||
        !parse_optional_u32(profile_json, "maximum_unmapped_fonts", profile.maximum_unmapped_fonts) ||
        !parse_optional_u32(profile_json, "minimum_digital_signatures", profile.minimum_digital_signatures) ||
        !parse_optional_u32(profile_json, "maximum_metadata_fields", profile.maximum_metadata_fields) ||
        !parse_optional_u32(profile_json, "maximum_sensitive_metadata_fields", profile.maximum_sensitive_metadata_fields)) {
        error = "Profile size, page, font, signature, and metadata limits must be unsigned integers.";
        return std::nullopt;
    }
    if (!parse_optional_bool(profile_json, "require_all_signatures_valid", profile.require_all_signatures_valid) ||
        !parse_optional_bool(profile_json, "require_structurally_valid", profile.require_structurally_valid)) {
        error = "Profile switches must be boolean values.";
        return std::nullopt;
    }
    if (profile_json.contains("encryption_policy")) {
        if (!profile_json["encryption_policy"].is_string()) {
            error = "encryption_policy must be a string.";
            return std::nullopt;
        }
        const auto policy = profile_json["encryption_policy"].get<std::string>();
        if (policy == "unrestricted") profile.encryption_policy = upload::UploadEncryptionPolicy::unrestricted;
        else if (policy == "require_unencrypted") profile.encryption_policy = upload::UploadEncryptionPolicy::require_unencrypted;
        else if (policy == "require_encrypted") profile.encryption_policy = upload::UploadEncryptionPolicy::require_encrypted;
        else {
            error = "Unknown encryption_policy value.";
            return std::nullopt;
        }
    }
    if (profile_json.contains("page_dimension_bounds")) {
        const auto& bounds = profile_json["page_dimension_bounds"];
        constexpr std::array<const char*, 4U> keys{{"minimum_width_points", "maximum_width_points",
                                                   "minimum_height_points", "maximum_height_points"}};
        if (!bounds.is_object()) {
            error = "page_dimension_bounds must be an object with four numeric limits.";
            return std::nullopt;
        }
        std::array<double, 4U> numbers{};
        for (std::size_t index = 0U; index < keys.size(); ++index) {
            if (!bounds.contains(keys[index]) || !bounds[keys[index]].is_number()) {
                error = "page_dimension_bounds must contain four numeric limits.";
                return std::nullopt;
            }
            numbers[index] = bounds[keys[index]].get<double>();
        }
        profile.page_dimension_bounds = upload::UploadPageDimensionBounds{
            numbers[0], numbers[1], numbers[2], numbers[3]};
    }

    if (!require_caller_facts) return parsed;

    const auto& facts_json = manifest["facts"];
    auto& facts = parsed.facts;
    const auto parse_text = [](const Json& value) { return parse_evidence_text(value); };
    const auto parse_signature_value = [](const Json& value) -> std::optional<upload::UploadFileSignature> {
        if (!value.is_string()) return std::nullopt;
        return parse_signature(value.get<std::string>());
    };
    const auto parse_bool = [](const Json& value) -> std::optional<bool> {
        if (!value.is_boolean()) return std::nullopt;
        return value.get<bool>();
    };
    const auto parse_dimensions = [](const Json& value) -> std::optional<std::vector<upload::UploadPageDimensions>> {
        if (!value.is_array() || value.size() > upload::kUploadDoctorMaximumPages) return std::nullopt;
        std::vector<upload::UploadPageDimensions> dimensions;
        dimensions.reserve(value.size());
        for (const auto& item : value) {
            if (!item.is_object() || !item.contains("width_points") || !item.contains("height_points") ||
                !item["width_points"].is_number() || !item["height_points"].is_number()) return std::nullopt;
            dimensions.push_back({item["width_points"].get<double>(), item["height_points"].get<double>()});
        }
        return dimensions;
    };
    const auto parse_structure = [](const Json& value) { return parse_validity(value); };
    const bool facts_valid =
        set_observation(facts_json, "extension", facts.extension, parse_text) &&
        set_observation(facts_json, "signature", facts.signature, parse_signature_value) &&
        set_observation(facts_json, "file_size_bytes", facts.file_size_bytes,
                        [](const Json& value) { return parse_u64(value); }) &&
        set_observation(facts_json, "page_count", facts.page_count,
                        [](const Json& value) { return parse_u32(value); }) &&
        set_observation(facts_json, "page_dimensions", facts.page_dimensions, parse_dimensions) &&
        set_observation(facts_json, "pdf_version", facts.pdf_version, parse_text) &&
        set_observation(facts_json, "encrypted", facts.encrypted, parse_bool) &&
        set_observation(facts_json, "unembedded_font_count", facts.unembedded_font_count,
                        [](const Json& value) { return parse_u32(value); }) &&
        set_observation(facts_json, "unmapped_font_count", facts.unmapped_font_count,
                        [](const Json& value) { return parse_u32(value); }) &&
        set_observation(facts_json, "digital_signature_count", facts.digital_signature_count,
                        [](const Json& value) { return parse_u32(value); }) &&
        set_observation(facts_json, "invalid_digital_signature_count", facts.invalid_digital_signature_count,
                        [](const Json& value) { return parse_u32(value); }) &&
        set_observation(facts_json, "metadata_field_count", facts.metadata_field_count,
                        [](const Json& value) { return parse_u32(value); }) &&
        set_observation(facts_json, "sensitive_metadata_field_count", facts.sensitive_metadata_field_count,
                        [](const Json& value) { return parse_u32(value); }) &&
        set_observation(facts_json, "structural_validity", facts.structural_validity, parse_structure);
    if (!facts_valid) {
        error = "Fact observations must use valid state/value pairs and supported bounded value types.";
        return std::nullopt;
    }
    return parsed;
}

[[nodiscard]] bool windows_path_is_remote_or_unknown(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path();
    if (root.empty()) return true;
    const auto type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM && type != DRIVE_RAMDISK;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] FileReadResult read_local_manifest(const std::filesystem::path& path) {
    FileReadResult result;
    if (path.empty() || path.filename().empty() ||
        path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        result.error = "Choose a manifest path with a filename and no more than 4 KiB of path data.";
        return result;
    }
    if (windows_path_is_remote_or_unknown(path)) {
        result.error = "Network and unclassified Windows drives are not opened; choose a local path.";
        return result;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        result.error = "The selected manifest could not be opened for local reading.";
        return result;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    LARGE_INTEGER size{};
    const bool ordinary = GetFileType(file) == FILE_TYPE_DISK &&
        GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) != 0 &&
        (attributes.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0U &&
        GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
        static_cast<unsigned long long>(size.QuadPart) <= kMaximumManifestBytes;
    if (!ordinary) {
        CloseHandle(file);
        result.error = "Choose an ordinary JSON manifest from 1 byte through 4 MiB.";
        return result;
    }
    result.bytes.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<char, 16U << 10U> buffer{};
    for (;;) {
        DWORD count{};
        if (ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr) == 0) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "The manifest could not be read completely.";
            return result;
        }
        if (count == 0U) break;
        if (count > kMaximumManifestBytes - result.bytes.size()) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "The manifest grew beyond 4 MiB while it was read.";
            return result;
        }
        result.bytes.append(buffer.data(), count);
    }
    CloseHandle(file);
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        result.error = "The selected manifest could not be opened without following its final path component.";
        return result;
    }
    struct stat information {};
    if (::fstat(descriptor, &information) != 0 || !S_ISREG(information.st_mode) || information.st_size <= 0 ||
        static_cast<std::uintmax_t>(information.st_size) > kMaximumManifestBytes) {
        ::close(descriptor);
        result.error = "Choose an ordinary JSON manifest from 1 byte through 4 MiB.";
        return result;
    }
    result.bytes.reserve(static_cast<std::size_t>(information.st_size));
    std::array<char, 16U << 10U> buffer{};
    for (;;) {
        const auto count = ::read(descriptor, buffer.data(), buffer.size());
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(descriptor);
            result.bytes.clear();
            result.error = "The manifest could not be read completely.";
            return result;
        }
        const auto amount = static_cast<std::size_t>(count);
        if (amount > kMaximumManifestBytes - result.bytes.size()) {
            ::close(descriptor);
            result.bytes.clear();
            result.error = "The manifest grew beyond 4 MiB while it was read.";
            return result;
        }
        result.bytes.append(buffer.data(), amount);
    }
    ::close(descriptor);
#endif
    if (result.bytes.empty()) result.error = "The selected manifest is empty.";
    return result;
}

[[nodiscard]] FileReadResult read_local_upload_file(const std::filesystem::path& path,
                                                     std::stop_token cancellation) {
    FileReadResult result;
    constexpr std::size_t maximum_bytes = upload::kUploadDoctorMaximumInspectionBytes;
    if (path.empty() || path.filename().empty() ||
        path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        result.code = nudglet::OperationErrorCode::invalid_input;
        result.error = "Choose a file path with a filename and no more than 4 KiB of path data.";
        return result;
    }
    if (windows_path_is_remote_or_unknown(path)) {
        result.code = nudglet::OperationErrorCode::unsupported;
        result.error = "Network and unclassified Windows drives are not opened; choose a local file.";
        return result;
    }
    if (cancellation.stop_requested()) {
        result.code = nudglet::OperationErrorCode::cancelled;
        result.error = "Local file reading was cancelled.";
        return result;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        result.error = "The selected file could not be opened for local reading.";
        return result;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    LARGE_INTEGER size{};
    const bool ordinary = GetFileType(file) == FILE_TYPE_DISK &&
        GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) != 0 &&
        (attributes.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0U &&
        GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
        static_cast<unsigned long long>(size.QuadPart) <= maximum_bytes;
    if (!ordinary) {
        CloseHandle(file);
        result.code = nudglet::OperationErrorCode::invalid_input;
        result.error = "Choose an ordinary local file from 1 byte through 32 MiB.";
        return result;
    }
    const auto expected_size = static_cast<std::size_t>(size.QuadPart);
    result.bytes.reserve(expected_size);
    std::array<char, 16U << 10U> buffer{};
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            result.bytes.clear();
            result.code = nudglet::OperationErrorCode::cancelled;
            result.error = "Local file reading was cancelled.";
            return result;
        }
        DWORD count{};
        if (ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr) == 0) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "The selected file could not be read completely.";
            return result;
        }
        if (count == 0U) break;
        if (count > maximum_bytes - result.bytes.size()) {
            CloseHandle(file);
            result.bytes.clear();
            result.code = nudglet::OperationErrorCode::invalid_input;
            result.error = "The selected file grew beyond the 32 MiB inspection limit.";
            return result;
        }
        result.bytes.append(buffer.data(), count);
    }
    LARGE_INTEGER final_size{};
    const bool unchanged_size = GetFileSizeEx(file, &final_size) != 0 &&
                                final_size.QuadPart == size.QuadPart && result.bytes.size() == expected_size;
    CloseHandle(file);
    if (!unchanged_size) {
        result.bytes.clear();
        result.error = "The selected file changed size while it was read; inspection was stopped.";
        return result;
    }
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        result.error = "The selected file could not be opened without following its final path component.";
        return result;
    }
    struct stat information {};
    if (::fstat(descriptor, &information) != 0 || !S_ISREG(information.st_mode) || information.st_size <= 0 ||
        static_cast<std::uintmax_t>(information.st_size) > maximum_bytes) {
        ::close(descriptor);
        result.code = nudglet::OperationErrorCode::invalid_input;
        result.error = "Choose an ordinary file from 1 byte through 32 MiB.";
        return result;
    }
    const auto expected_size = static_cast<std::size_t>(information.st_size);
    result.bytes.reserve(expected_size);
    std::array<char, 16U << 10U> buffer{};
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(descriptor);
            result.bytes.clear();
            result.code = nudglet::OperationErrorCode::cancelled;
            result.error = "Local file reading was cancelled.";
            return result;
        }
        const auto count = ::read(descriptor, buffer.data(), buffer.size());
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(descriptor);
            result.bytes.clear();
            result.error = "The selected file could not be read completely.";
            return result;
        }
        const auto amount = static_cast<std::size_t>(count);
        if (amount > maximum_bytes - result.bytes.size()) {
            ::close(descriptor);
            result.bytes.clear();
            result.code = nudglet::OperationErrorCode::invalid_input;
            result.error = "The selected file grew beyond the 32 MiB inspection limit.";
            return result;
        }
        result.bytes.append(buffer.data(), amount);
    }
    struct stat final_information {};
    const bool unchanged_size = ::fstat(descriptor, &final_information) == 0 &&
                                final_information.st_size == information.st_size &&
                                result.bytes.size() == expected_size;
    ::close(descriptor);
    if (!unchanged_size) {
        result.bytes.clear();
        result.error = "The selected file changed size while it was read; inspection was stopped.";
        return result;
    }
#endif
    if (result.bytes.empty()) {
        result.code = nudglet::OperationErrorCode::invalid_input;
        result.error = "The selected file is empty.";
    }
    return result;
}

[[nodiscard]] bool same_local_path(const std::filesystem::path& left,
                                   const std::filesystem::path& right) {
    std::error_code error;
    if (std::filesystem::equivalent(left, right, error) && !error) return true;
    error.clear();
    auto left_absolute = std::filesystem::absolute(left, error);
    if (error) return false;
    error.clear();
    auto right_absolute = std::filesystem::absolute(right, error);
    if (error) return false;
    left_absolute = left_absolute.lexically_normal();
    right_absolute = right_absolute.lexically_normal();
#if defined(_WIN32)
    const auto left_native = left_absolute.native();
    const auto right_native = right_absolute.native();
    return left_native.size() == right_native.size() &&
        CompareStringOrdinal(left_native.data(), static_cast<int>(left_native.size()),
                             right_native.data(), static_cast<int>(right_native.size()), TRUE) == CSTR_EQUAL;
#else
    return left_absolute == right_absolute;
#endif
}

[[nodiscard]] bool write_new_upload_copy(const std::filesystem::path& path,
                                         std::string_view bytes,
                                         std::string& error) {
    if (path.empty() || path.filename().empty() ||
        path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes ||
        bytes.empty() || bytes.size() > upload::kUploadDoctorMaximumInspectionBytes) {
        error = "Choose a valid local output path for a non-empty verified copy no larger than 32 MiB.";
        return false;
    }
    if (windows_path_is_remote_or_unknown(path)) {
        error = "Network and unclassified Windows drives are not used for extension copies.";
        return false;
    }
    std::error_code filesystem_error;
    const auto parent = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
    if (!std::filesystem::is_directory(parent, filesystem_error) || filesystem_error) {
        error = "The destination folder must already exist and be a directory.";
        return false;
    }
    const auto data = std::as_bytes(std::span<const char>(bytes.data(), bytes.size()));
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        error = code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
            ? "That destination already exists. Existing files and the source are never replaced."
            : "The new verified extension copy could not be created.";
        return false;
    }
    bool success = true;
    std::size_t offset{};
    while (success && offset < data.size()) {
        const DWORD amount = static_cast<DWORD>(std::min<std::size_t>(data.size() - offset, 16U << 10U));
        DWORD written{};
        if (WriteFile(file, data.data() + offset, amount, &written, nullptr) == 0 || written == 0U) {
            error = "The complete verified extension copy could not be written.";
            success = false;
        } else {
            offset += static_cast<std::size_t>(written);
        }
    }
    if (success && FlushFileBuffers(file) == 0) {
        error = "The new extension copy could not be flushed to disk.";
        success = false;
    }
    LARGE_INTEGER zero{};
    if (success && SetFilePointerEx(file, zero, nullptr, FILE_BEGIN) == 0) {
        error = "The extension copy could not be rewound for exact read-back verification.";
        success = false;
    }
    std::array<std::byte, 16U << 10U> readback{};
    offset = 0U;
    while (success && offset < data.size()) {
        const DWORD amount = static_cast<DWORD>(std::min<std::size_t>(readback.size(), data.size() - offset));
        DWORD received{};
        if (ReadFile(file, readback.data(), amount, &received, nullptr) == 0 || received == 0U ||
            !std::equal(readback.begin(), readback.begin() + static_cast<std::ptrdiff_t>(received),
                        data.begin() + static_cast<std::ptrdiff_t>(offset))) {
            error = "The saved extension copy did not match the independently verified source bytes.";
            success = false;
        } else {
            offset += static_cast<std::size_t>(received);
        }
    }
    LARGE_INTEGER final_size{};
    if (success && (GetFileSizeEx(file, &final_size) == 0 || final_size.QuadPart < 0 ||
                    static_cast<std::uint64_t>(final_size.QuadPart) != data.size())) {
        error = "The saved extension copy has an unexpected byte count.";
        success = false;
    }
    if (!success) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    }
    if (CloseHandle(file) == 0 && success) {
        error = "The verified extension copy could not be closed cleanly.";
        success = false;
    }
    return success;
#else
    int flags = O_RDWR | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(path.c_str(), flags, S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        error = errno == EEXIST ? "That destination already exists. Existing files and the source are never replaced."
                                : "The new verified extension copy could not be created.";
        return false;
    }
    struct stat created{};
    const bool created_identity_known = ::fstat(descriptor, &created) == 0;
    bool success = created_identity_known && S_ISREG(created.st_mode);
    std::size_t offset{};
    while (success && offset < data.size()) {
        const auto amount = std::min<std::size_t>(16U << 10U, data.size() - offset);
        const auto written = ::write(descriptor, data.data() + offset, amount);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            error = "The complete verified extension copy could not be written.";
            success = false;
        } else {
            offset += static_cast<std::size_t>(written);
        }
    }
    if (success && ::fsync(descriptor) != 0) {
        error = "The new extension copy could not be flushed to disk.";
        success = false;
    }
    if (success && ::lseek(descriptor, 0, SEEK_SET) < 0) {
        error = "The extension copy could not be rewound for exact read-back verification.";
        success = false;
    }
    std::array<std::byte, 16U << 10U> readback{};
    offset = 0U;
    while (success && offset < data.size()) {
        const auto amount = std::min<std::size_t>(readback.size(), data.size() - offset);
        const auto received = ::read(descriptor, readback.data(), amount);
        if (received < 0 && errno == EINTR) continue;
        if (received <= 0 || !std::equal(readback.begin(), readback.begin() + std::max<std::ptrdiff_t>(received, 0),
                                          data.begin() + static_cast<std::ptrdiff_t>(offset))) {
            error = "The saved extension copy did not match the independently verified source bytes.";
            success = false;
        } else {
            offset += static_cast<std::size_t>(received);
        }
    }
    struct stat final_information{};
    if (success && (::fstat(descriptor, &final_information) != 0 || final_information.st_size < 0 ||
                    static_cast<std::uint64_t>(final_information.st_size) != data.size())) {
        error = "The saved extension copy has an unexpected byte count.";
        success = false;
    }
    if (!success) {
        struct stat path_information{};
        if (created_identity_known &&
            ::fstatat(AT_FDCWD, path.c_str(), &path_information, AT_SYMLINK_NOFOLLOW) == 0 &&
            path_information.st_dev == created.st_dev && path_information.st_ino == created.st_ino) {
            (void)::unlink(path.c_str());
        }
    }
    if (::close(descriptor) != 0 && success) {
        error = "The verified extension copy could not be closed cleanly.";
        success = false;
        struct stat path_information{};
        if (created_identity_known &&
            ::fstatat(AT_FDCWD, path.c_str(), &path_information, AT_SYMLINK_NOFOLLOW) == 0 &&
            path_information.st_dev == created.st_dev && path_information.st_ino == created.st_ino) {
            (void)::unlink(path.c_str());
        }
    }
    return success;
#endif
}

[[nodiscard]] std::optional<std::filesystem::path> choose_extension_copy_path(
    const std::filesystem::path& source, std::string_view extension, std::string& error) {
    std::string normalized;
    if (!normalized_extension(extension, normalized)) {
        error = "The verified extension option is malformed.";
        return std::nullopt;
    }
    Fl_Native_File_Chooser chooser;
    chooser.title("Save a new byte-for-byte verified extension copy");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(Fl_Native_File_Chooser::USE_FILTER_EXT);
    const std::string filter = "Verified copy (*." + normalized + ")\t*." + normalized;
    chooser.filter(filter.c_str());
    auto suggested = source.parent_path() / source.stem();
    suggested += std::filesystem::path(".upload-doctor-copy.");
    suggested += std::filesystem::u8path(normalized);
    const auto suggested_utf8 = suggested.u8string();
    const std::string suggested_text(reinterpret_cast<const char*>(suggested_utf8.data()), suggested_utf8.size());
    chooser.preset_file(suggested_text.c_str());
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local output picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The selected output path exceeds the 4 KiB path limit.";
        return std::nullopt;
    }
    try {
        auto output = std::filesystem::u8path(selected_text);
        std::string output_extension;
        const auto filename_extension = output.extension().u8string();
        const std::string extension_text(reinterpret_cast<const char*>(filename_extension.data()), filename_extension.size());
        if (output.empty() || output.filename().empty() ||
            !normalized_extension(extension_text, output_extension) || output_extension != normalized) {
            error = "The new copy must keep the independently verified ." + normalized + " extension.";
            return std::nullopt;
        }
        return output;
    } catch (const std::exception&) {
        error = "The selected output path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_manifest(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Open a local Upload Doctor profile and evidence manifest");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("JSON manifests\t*.{json,JSON}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local manifest picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the 4 KiB path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a manifest path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_upload_file(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a local file for Upload Doctor inspection");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Supported file types\t*.{pdf,PDF,jpg,JPG,jpeg,JPEG,png,PNG,tif,TIF,tiff,TIFF,docx,DOCX,docm,DOCM,dotx,Dotx,xlsx,XLSX,xlsm,XLSM,xltx,XLTX,pptx,PPTX,pptm,PPTM,potx,POTX,odt,ODT,ods,ODS,odp,ODP,txt,TXT,csv,CSV,md,MD,log,LOG}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local file picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the 4 KiB path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a local file path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::string path_component_utf8(const std::filesystem::path& path, bool extension) {
    const auto component = extension ? path.extension().u8string() : path.filename().u8string();
    std::string result;
    result.reserve(component.size());
    for (const char8_t byte : component) result.push_back(static_cast<char>(byte));
    return result;
}

[[nodiscard]] std::string value_for_fact(const upload::UploadDoctorFacts& facts,
                                        upload::UploadDoctorFactKind kind) {
    switch (kind) {
    case upload::UploadDoctorFactKind::extension:
        return facts.extension.value ? "Value: " + safe_display(*facts.extension.value) : "No value supplied.";
    case upload::UploadDoctorFactKind::signature:
        return facts.signature.value ? "Value: " + std::string(upload::to_string(*facts.signature.value)) : "No value supplied.";
    case upload::UploadDoctorFactKind::file_size:
        return facts.file_size_bytes.value ? "Value: " + std::to_string(*facts.file_size_bytes.value) + " bytes." : "No value supplied.";
    case upload::UploadDoctorFactKind::page_count:
        return facts.page_count.value ? "Value: " + std::to_string(*facts.page_count.value) + " page(s)." : "No value supplied.";
    case upload::UploadDoctorFactKind::page_dimensions:
        if (!facts.page_dimensions.value) return "No value supplied.";
        {
            constexpr std::size_t maximum_dimensions_shown = 128U;
            const auto& dimensions = *facts.page_dimensions.value;
            std::string detail = "Page dimensions in points (" + std::to_string(dimensions.size()) +
                                 " page(s) observed):\n";
            const auto shown = std::min(dimensions.size(), maximum_dimensions_shown);
            for (std::size_t index = 0U; index < shown; ++index) {
                detail.append("Page ").append(std::to_string(index + 1U)).append(": ")
                    .append(std::to_string(dimensions[index].width_points)).append(" × ")
                    .append(std::to_string(dimensions[index].height_points)).append(" pt\n");
            }
            if (shown < dimensions.size()) {
                detail.append("Only the first ").append(std::to_string(shown))
                    .append(" page dimensions are shown.");
            }
            return detail;
        }
    case upload::UploadDoctorFactKind::pdf_version:
        return facts.pdf_version.value ? "Value: " + safe_display(*facts.pdf_version.value) : "No value supplied.";
    case upload::UploadDoctorFactKind::encryption:
        return facts.encrypted.value ? (*facts.encrypted.value ? "Value: encrypted." : "Value: not encrypted.") : "No value supplied.";
    case upload::UploadDoctorFactKind::unembedded_fonts:
        return facts.unembedded_font_count.value
            ? "Value: " + std::to_string(*facts.unembedded_font_count.value) +
                  ". This counts font uses with no embedded-program reference in the inspected resources."
            : "No value supplied.";
    case upload::UploadDoctorFactKind::unmapped_fonts:
        return facts.unmapped_font_count.value
            ? "Value: " + std::to_string(*facts.unmapped_font_count.value) +
                  ". ToUnicode stream presence is checked; mapping contents and glyph coverage are not."
            : "No value supplied.";
    case upload::UploadDoctorFactKind::digital_signatures:
        return facts.digital_signature_count.value
            ? "Signed field count: " + std::to_string(*facts.digital_signature_count.value) +
                  ". Cryptographic validity, certificates, and trust are not checked."
            : "No value supplied.";
    case upload::UploadDoctorFactKind::invalid_digital_signatures:
        return facts.invalid_digital_signature_count.value
            ? "Structurally malformed ByteRange count: " +
                  std::to_string(*facts.invalid_digital_signature_count.value) +
                  ". Cryptographic validity, certificates, and trust are not checked."
            : "No value supplied.";
    case upload::UploadDoctorFactKind::metadata_fields:
        return facts.metadata_field_count.value
            ? "Info property count: " + std::to_string(*facts.metadata_field_count.value) +
                  ". XMP property names are not enumerated."
            : "No value supplied.";
    case upload::UploadDoctorFactKind::sensitive_metadata_fields:
        return facts.sensitive_metadata_field_count.value
            ? "Known identifying property-name count: " +
                  std::to_string(*facts.sensitive_metadata_field_count.value) +
                  ". Metadata values are not inspected for sensitivity; XMP properties are not enumerated."
            : "No value supplied.";
    case upload::UploadDoctorFactKind::structural_validity:
        if (!facts.structural_validity.value) return "No value supplied.";
        switch (*facts.structural_validity.value) {
        case upload::UploadStructuralValidity::valid:
            return "Value: valid under bounded qpdf parsing and traversals. This is not full PDF conformance. ";
        case upload::UploadStructuralValidity::invalid:
            return "Value: invalid; qpdf could not parse the document. This is not a PDF/A conformance check.";
        case upload::UploadStructuralValidity::incomplete:
            return "Value: incomplete; warnings or traversal limits prevent a complete structural result.";
        }
    }
    return "No value supplied.";
}

} // namespace

class UploadDoctorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_page(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        {
            std::lock_guard lock(mutex_);
            if (completion_) wipe_sensitive_bytes(completion_->copy_bytes);
            completion_.reset();
        }
        wipe_sensitive_bytes(copy_bytes_);
        if (page_ != nullptr) {
            if (page_->parent() != nullptr) page_->parent()->remove(page_);
            delete page_;
        }
    }

private:
    static void action_callback(Fl_Widget*, void* raw) {
        auto* context = static_cast<ActionContext*>(raw);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->perform(context->action);
    }

    static void poll_callback(void* raw) { static_cast<Impl*>(raw)->poll(); }

    static void editor_callback(Fl_Widget*, void* raw) {
        auto* self = static_cast<Impl*>(raw);
        if (self != nullptr && !self->loading_manifest_ && !self->busy_) self->invalidate_report();
    }

    static void browser_callback(Fl_Widget*, void* raw) {
        auto* self = static_cast<Impl*>(raw);
        if (self != nullptr) self->show_selected_entry();
    }

    void bind(Fl_Widget* widget, Action action) {
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        widget->callback(action_callback, context.get());
        contexts_.push_back(std::move(context));
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 16;
        const int full = std::max(240, width - 32);
        const int footer_y = y + height - 36;

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Upload Doctor");
        page_->begin();

        auto* title = new Fl_Box(left, y + 8, full, 28, "Upload Doctor");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(17);
        auto* intro = new Fl_Box(left, y + 38, full, 46,
            "Inspect a selected local file (32 MiB maximum) or evaluate caller facts against a profile. Only supported, profile-compliant byte-for-byte extension copies may be offered; cryptographic signatures and trust are not validated, and conversion and other repairs are unavailable.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(11);

        open_ = new Fl_Button(left, y + 90, 224, 30, "Open profile & evidence manifest…");
        bind(open_, Action::open_manifest);
        choose_file_ = new Fl_Button(left + 234, y + 90, 174, 30, "Choose local file…");
        bind(choose_file_, Action::choose_file);
        evaluate_ = new Fl_Button(left + 418, y + 90, 142, 30, "Evaluate profile");
        evaluate_->labelfont(FL_BOLD);
        bind(evaluate_, Action::evaluate);
        cancel_ = new Fl_Button(left + 568, y + 90, 80, 30, "Cancel");
        cancel_->deactivate();
        bind(cancel_, Action::cancel);
        clear_ = new Fl_Button(left + 654, y + 90, 75, 30, "Clear");
        bind(clear_, Action::clear);
        auto* bounds = new Fl_Box(left + 737, y + 90, std::max(1, full - 737), 30,
            "Local-only; no source edits. POSIX network mounts cannot be identified reliably.");
        bounds->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        bounds->labelsize(10);

        source_label_ = new Fl_Box(left, y + 122, full, 22,
            "No local file selected; manifest caller facts will be used.");
        source_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        source_label_->labelsize(10);

        manifest_ = new Fl_Multiline_Input(left, y + 148, full, 230,
                                           "Upload profile & optional caller evidence (JSON)");
        manifest_->align(FL_ALIGN_TOP_LEFT);
        manifest_->maximum_size(static_cast<int>(kMaximumManifestBytes));
        manifest_->when(FL_WHEN_CHANGED);
        manifest_->callback(editor_callback, this);

        status_ = new Fl_Box(left, y + 382, full, 24, "Open or enter a manifest, then evaluate its profile.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);
        summary_ = new Fl_Multiline_Output(left, y + 410, full, 68,
            "Readiness is evaluated against observations from the selected local file or facts supplied by the caller.");
        summary_->readonly(true);
        summary_->textsize(10);

        candidates_ = new Fl_Box(left, y + 482, full, 42,
            "Extension-copy options are created only for explicitly selected local bytes after independent inspection and complete checks against this profile.");
        candidates_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        candidates_->labelsize(10);
        candidates_->color(fl_rgb_color(246U, 247U, 248U));

        save_copy_ = new Fl_Button(left, y + 528, 236, 27, "Save selected verified copy…");
        bind(save_copy_, Action::save_copy);
        save_copy_->deactivate();

        const int review_y = y + 562;
        view_ = new Fl_Choice(left, review_y, 204, 27, "Review");
        view_->add("Issues");
        view_->add("Evidence coverage");
        view_->add("Correction candidates");
        view_->value(0);
        bind(view_, Action::view_changed);
        auto* review_caption = new Fl_Box(left + 212, review_y, full - 212, 24, "Review findings and evidence coverage");
        review_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        review_caption->labelsize(10);

        const int list_top = review_y + 32;
        const int list_bottom = footer_y - 4;
        const int list_height = std::max(96, list_bottom - list_top);
        const int list_width = std::max(220, full * 36 / 100);
        entries_ = new Fl_Browser(left, list_top, list_width, list_height, "Issues / evidence / candidates");
        entries_->type(FL_HOLD_BROWSER);
        entries_->textsize(10);
        entries_->callback(browser_callback, this);
        detail_ = new Fl_Multiline_Output(left + list_width + 10, list_top,
            std::max(160, full - list_width - 10), list_height, "Selected finding details");
        detail_->readonly(true);
        detail_->textsize(10);

        previous_ = new Fl_Button(left, footer_y, 88, 28, "Previous");
        next_ = new Fl_Button(left + 96, footer_y, 88, 28, "Next");
        page_label_ = new Fl_Box(left + 192, footer_y, 180, 28, "Page 0 of 0");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        bind(previous_, Action::previous_page);
        bind(next_, Action::next_page);
        previous_->deactivate();
        next_->deactivate();

        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view text) {
        const auto label = safe_display(text);
        status_->copy_label(label.c_str());
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            open_->deactivate();
            choose_file_->deactivate();
            evaluate_->deactivate();
            clear_->deactivate();
            manifest_->deactivate();
            cancel_->activate();
            save_copy_->deactivate();
        } else {
            open_->activate();
            choose_file_->activate();
            evaluate_->activate();
            clear_->activate();
            manifest_->activate();
            cancel_->deactivate();
            update_save_button();
        }
    }

    void update_save_button() {
        if (save_copy_ == nullptr) return;
        const bool selected_verified_option = !busy_ && !copy_bytes_.empty() && report_ &&
            static_cast<ReviewView>(view_->value()) == ReviewView::corrections &&
            entries_ != nullptr && entries_->value() > 0;
        if (!selected_verified_option) {
            save_copy_->deactivate();
            return;
        }
        const auto index = page_index_ * kReviewRowsPerPage + static_cast<std::size_t>(entries_->value() - 1);
        if (index < entries_model_.size() && entries_model_[index].extension_proposal_index) save_copy_->activate();
        else save_copy_->deactivate();
    }

    void clear_result() {
        wipe_sensitive_bytes(copy_bytes_);
        report_.reset();
        extension_copy_plan_.reset();
        report_evidence_source_.clear();
        candidates_->copy_label("Extension-copy options require a selected local file, a supported signature/extension pair, and complete profile checks. Other repairs are not implemented.");
        entries_model_.clear();
        page_index_ = 0U;
        entries_->clear();
        detail_->value("Run an evaluation to show profile issues, evidence coverage, and candidate scope.");
        summary_->value("No current readiness report. Selected files are inspected locally and are not uploaded or modified.");
        previous_->deactivate();
        next_->deactivate();
        save_copy_->deactivate();
        page_label_->copy_label("Page 0 of 0");
    }

    void invalidate_report() {
        clear_result();
        set_status("Manifest changed. Evaluate it again to refresh readiness and findings.");
    }

    void open_manifest() {
        std::string error;
        const auto selected = choose_manifest(error);
        if (!error.empty()) set_status(error);
        if (!selected) return;
        const auto loaded = read_local_manifest(*selected);
        if (!loaded.error.empty()) {
            set_status(loaded.error);
            return;
        }
        loading_manifest_ = true;
        manifest_->value(loaded.bytes.c_str());
        loading_manifest_ = false;
        clear_result();
        set_status("Local manifest loaded. Choose a local file to replace its facts with bounded inspection results, or use its caller facts.");
    }

    void choose_local_file() {
        std::string error;
        const auto selected = choose_upload_file(error);
        if (!error.empty()) set_status(error);
        if (!selected) return;
        selected_file_ = *selected;
        const auto name = safe_display(path_component_utf8(*selected_file_, false));
        source_label_->copy_label(("Selected local file: " + name + " (read only during evaluation). ").c_str());
        clear_result();
        set_status("Local file selected. Its bounded supported facts will replace manifest caller facts during evaluation.");
    }

    void start_evaluation() {
        if (busy_) return;
        const char* raw = manifest_->value();
        std::string source = raw == nullptr ? std::string{} : std::string(raw);
        if (source.size() > kMaximumManifestBytes) {
            set_status("Manifest exceeds the 4 MiB desktop input limit.");
            return;
        }
        const auto selected_file = selected_file_;
        clear_result();
        set_busy(true);
        set_status(selected_file ? "Reading and inspecting the selected local file, then evaluating its profile."
                                 : "Parsing the bounded manifest and evaluating its profile against caller-provided facts.");
        summary_->value(selected_file
                            ? "Evaluation is running locally. The file is read-only, capped at 32 MiB, and never uploaded."
                            : "Evaluation is running locally against manifest facts. No document is uploaded or modified.");
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
        }
        try {
            worker_ = std::jthread([this, source = std::move(source), selected_file](std::stop_token cancellation) {
                Completion completed;
                try {
                    std::string parse_error;
                    auto parsed = parse_manifest(source, cancellation, parse_error, !selected_file.has_value());
                    if (!parsed) {
                        completed.error = nudglet::OperationError{
                            cancellation.stop_requested() ? nudglet::OperationErrorCode::cancelled
                                                          : nudglet::OperationErrorCode::invalid_input,
                            std::move(parse_error)};
                    } else if (cancellation.stop_requested()) {
                        completed.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                            "Upload profile evaluation was cancelled."};
                    } else {
                        upload::UploadDoctorFacts facts;
                        if (selected_file) {
                            auto file = read_local_upload_file(*selected_file, cancellation);
                            if (!file.error.empty()) {
                                completed.error = nudglet::OperationError{file.code, std::move(file.error)};
                            } else if (cancellation.stop_requested()) {
                                completed.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                    "Upload Doctor file inspection was cancelled."};
                            } else {
                                SensitiveStringGuard wipe_file_bytes(file.bytes);
                                const auto extension = path_component_utf8(*selected_file, true);
                                const auto file_bytes = std::as_bytes(
                                    std::span<const char>(file.bytes.data(), file.bytes.size()));
                                const auto inspected = upload::inspect_upload_file(file_bytes, extension, {}, cancellation);
                                if (const auto* error = std::get_if<nudglet::OperationError>(&inspected)) {
                                    completed.error = *error;
                                } else {
                                    facts = std::get<upload::UploadDoctorFacts>(inspected);
                                    completed.evidence_source = "Selected local file: " +
                                        safe_display(path_component_utf8(*selected_file, false));
                                    const auto plan = upload::plan_upload_extension_copies(
                                        parsed->profile, file_bytes, extension, {}, {}, cancellation);
                                    if (const auto* plan_error = std::get_if<nudglet::OperationError>(&plan)) {
                                        completed.error = *plan_error;
                                    } else {
                                        completed.extension_copy_plan =
                                            std::get<upload::UploadDoctorExtensionCopyPlan>(plan);
                                        if (!completed.extension_copy_plan->proposals.empty()) {
                                            completed.copy_bytes = std::move(file.bytes);
                                        }
                                    }
                                }
                            }
                        } else {
                            facts = parsed->facts;
                            completed.evidence_source = "Caller-supplied manifest facts";
                        }
                        if (!completed.error && !cancellation.stop_requested()) {
                            const auto result = upload::inspect_upload_requirements(parsed->profile, facts,
                                                                                     {}, {}, {}, cancellation);
                            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                                completed.error = *error;
                            } else {
                                completed.report = std::get<upload::UploadDoctorReport>(result);
                            }
                        } else if (!completed.error) {
                            completed.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                "Upload profile evaluation was cancelled."};
                        }
                    }
                } catch (const std::exception&) {
                    completed.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "Upload profile evaluation stopped after a processing error."};
                } catch (...) {
                    completed.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "Upload profile evaluation stopped after an unknown processing error."};
                }
                std::lock_guard lock(mutex_);
                completion_ = std::move(completed);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local evaluation worker could not be started.");
            summary_->value("No readiness report was produced. The manifest was not modified.");
            return;
        }
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
        poll_scheduled_ = true;
    }

    void poll() {
        poll_scheduled_ = false;
        std::optional<Completion> completed;
        {
            std::lock_guard lock(mutex_);
            if (completion_) {
                completed = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completed) {
            if (busy_) {
                Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, this);
                poll_scheduled_ = true;
            }
            return;
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completed->error) {
            const auto message = completed->error->message;
            wipe_sensitive_bytes(completed->copy_bytes);
            set_status(message);
            summary_->value(message.c_str());
            return;
        }
        if (!completed->report) {
            wipe_sensitive_bytes(completed->copy_bytes);
            set_status("Upload Doctor returned no report.");
            return;
        }
        report_ = std::move(completed->report);
        extension_copy_plan_ = std::move(completed->extension_copy_plan);
        copy_bytes_ = std::move(completed->copy_bytes);
        report_evidence_source_ = std::move(completed->evidence_source);
        if (extension_copy_plan_) {
            const auto notice = safe_display(extension_copy_plan_->notice);
            candidates_->copy_label(notice.c_str());
        } else {
            candidates_->copy_label("No extension-copy options were generated. Caller-facts manifests remain read-only.");
        }
        build_summary();
        render_entries();
        const std::string plan_notice = extension_copy_plan_ ? " " + extension_copy_plan_->notice :
            " Caller-provided facts are read-only and never produce file-copy options.";
        set_status("Profile evaluation completed using " + report_evidence_source_ + ". Review evidence states and unsupported facts." + plan_notice);
    }

    void build_summary() {
        if (!report_) return;
        const auto& report = *report_;
        std::size_t observed = 0U;
        std::size_t partial = 0U;
        std::size_t unavailable = 0U;
        std::size_t failed = 0U;
        for (const auto& evidence : report.fact_availability) {
            switch (evidence.state) {
            case upload::UploadObservationState::observed: ++observed; break;
            case upload::UploadObservationState::partial: ++partial; break;
            case upload::UploadObservationState::unavailable: ++unavailable; break;
            case upload::UploadObservationState::failed: ++failed; break;
            }
        }
        std::string summary = "Profile: ";
        summary.append(safe_display(report.profile_id)).append("\nReadiness: ");
        if (!report.profile_checks_complete) {
            summary.append("not established; one or more configured checks lack complete evidence");
        } else if (!report.profile_compliant) {
            summary.append("does not meet one or more configured requirements");
        } else {
            summary.append("meets the checked requirements in this profile");
        }
        summary.append(".\nEvidence states: ").append(std::to_string(observed)).append(" observed, ")
            .append(std::to_string(partial)).append(" partial, ").append(std::to_string(unavailable))
            .append(" unavailable, ").append(std::to_string(failed)).append(" failed.\nFindings: ")
            .append(std::to_string(report.issues.size()));
        if (report.issues_truncated) summary.append(" (issue limit reached)");
        summary.append(".\nEvidence source: ").append(report_evidence_source_)
            .append(". Configured checks only; unconfigured portal rules are not assessed. Other correction actions are not implemented.");
        summary.append(" Source data mutated: ").append(report.source_data_mutated ? "yes" : "no").append(".");
        summary_->value(summary.c_str());
    }

    [[nodiscard]] std::size_t view_count() const {
        if (!report_) return 0U;
        return entries_model_.size();
    }

    [[nodiscard]] std::size_t page_count() const {
        const auto count = view_count();
        return count == 0U ? 0U : (count + kReviewRowsPerPage - 1U) / kReviewRowsPerPage;
    }

    void update_page_controls() {
        const auto pages = page_count();
        page_label_->copy_label(("Page " + std::to_string(pages == 0U ? 0U : page_index_ + 1U) +
                                 " of " + std::to_string(pages)).c_str());
        if (pages == 0U || page_index_ == 0U) previous_->deactivate();
        else previous_->activate();
        if (pages == 0U || page_index_ + 1U >= pages) next_->deactivate();
        else next_->activate();
    }

    void build_entries() {
        entries_model_.clear();
        if (!report_) return;
        switch (static_cast<ReviewView>(view_->value())) {
        case ReviewView::issues:
            for (const auto& issue : report_->issues) {
                std::string title = "[";
                title.append(upload::to_string(issue.severity)).append("] ")
                    .append(upload::to_string(issue.kind)).append(" — ")
                    .append(upload::to_string(issue.related_fact));
                if (issue.first_page_index) title.append(" — page ").append(std::to_string(*issue.first_page_index + 1U));
                if (issue.occurrence_count > 1U)
                    title.append(" ×").append(std::to_string(issue.occurrence_count));
                std::string detail = "Severity: ";
                detail.append(upload::to_string(issue.severity)).append("\nIssue: ")
                    .append(upload::to_string(issue.kind)).append("\nRelated fact: ")
                    .append(upload::to_string(issue.related_fact));
                if (issue.first_page_index) detail.append("\nFirst affected page: ").append(std::to_string(*issue.first_page_index + 1U));
                detail.append("\nOccurrences: ").append(std::to_string(issue.occurrence_count))
                    .append("\n\nExplanation: ").append(issue.explanation)
                    .append("\n\nRecommended correction: ").append(issue.recommendation);
                entries_model_.push_back({safe_display(title), safe_display(detail)});
            }
            if (report_->issues.empty()) {
                entries_model_.push_back({"No profile issues", "No issues were reported for the supplied facts and configured checks. This result does not establish that the receiving portal has no other requirements."});
            }
            if (report_->issues_truncated) {
                entries_model_.push_back({"Issue list truncated", "The core issue limit was reached. Review the configured profile and evidence; this report may omit additional findings."});
            }
            break;
        case ReviewView::evidence:
            for (const auto& evidence : report_->fact_availability) {
                std::string title(upload::to_string(evidence.fact));
                title.append(" — ").append(upload::to_string(evidence.state));
                std::string detail = "Fact: ";
                detail.append(upload::to_string(evidence.fact)).append("\nFact state: ")
                    .append(upload::to_string(evidence.state)).append("\nEvidence source: ")
                    .append(report_evidence_source_).append("\n")
                    .append(value_for_fact(report_->observed_facts, evidence.fact));
                if (evidence.fact == upload::UploadDoctorFactKind::invalid_digital_signatures) {
                    detail.append("\nStructural ByteRange evidence does not validate signature cryptography or trust.");
                }
                entries_model_.push_back({safe_display(title), safe_display(detail)});
            }
            break;
        case ReviewView::corrections:
            if (extension_copy_plan_ && !extension_copy_plan_->proposals.empty()) {
                for (std::size_t index = 0U; index < extension_copy_plan_->proposals.size(); ++index) {
                    const auto& proposal = extension_copy_plan_->proposals[index];
                    std::string title = "Byte-for-byte copy as ." + proposal.output_extension;
                    if (proposal.extension_choice_is_ambiguous) title.append(" — ambiguous format");
                    std::string detail = "Proposed extension: .";
                    detail.append(safe_display(proposal.output_extension)).append("\nAction: change_extension")
                        .append("\nIndependent verifier: ").append(safe_display(proposal.verifier_id))
                        .append("\nExact candidate SHA-256: ").append(proposal.output_sha256_hex)
                        .append("\nExact candidate bytes: ").append(std::to_string(proposal.output_bytes))
                        .append("\nEvery configured profile check passed: ")
                        .append(proposal.profile_compliant ? "yes" : "no")
                        .append("\nSource bytes are copied unchanged. Saving creates a new file and never replaces an existing file or the source.");
                    if (proposal.extension_choice_is_ambiguous && extension_copy_plan_) {
                        detail.append("\n\nAmbiguity: ").append(extension_copy_plan_->notice);
                    }
                    entries_model_.push_back({safe_display(title), safe_display(detail), index});
                }
            } else {
                const std::string explanation = extension_copy_plan_ ? extension_copy_plan_->notice :
                    "No local file was selected. Caller-facts-only manifests are read-only and never create file-copy options.";
                entries_model_.push_back({"No verified extension-copy options", safe_display(explanation)});
            }
            break;
        }
    }

    void render_entries() {
        entries_->clear();
        detail_->value("");
        build_entries();
        const auto count = entries_model_.size();
        const auto begin = std::min(page_index_ * kReviewRowsPerPage, count);
        const auto end = std::min(count, begin + kReviewRowsPerPage);
        for (std::size_t index = begin; index < end; ++index) entries_->add(entries_model_[index].title.c_str());
        update_page_controls();
        if (end > begin) {
            entries_->value(1);
            show_selected_entry();
        } else {
            detail_->value("No entries are available in this review view.");
        }
    }

    void show_selected_entry() {
        if (entries_model_.empty() || entries_->value() <= 0) {
            update_save_button();
            return;
        }
        const auto index = page_index_ * kReviewRowsPerPage + static_cast<std::size_t>(entries_->value() - 1);
        if (index >= entries_model_.size()) {
            update_save_button();
            return;
        }
        detail_->value(entries_model_[index].detail.c_str());
        update_save_button();
    }

    void save_selected_copy() {
        if (busy_ || copy_bytes_.empty() || !selected_file_ || !extension_copy_plan_ ||
            static_cast<ReviewView>(view_->value()) != ReviewView::corrections || entries_->value() <= 0) {
            set_status("Select a verified extension-copy option from an explicitly selected local file first.");
            return;
        }
        const auto entry_index = page_index_ * kReviewRowsPerPage +
                                 static_cast<std::size_t>(entries_->value() - 1);
        if (entry_index >= entries_model_.size() || !entries_model_[entry_index].extension_proposal_index) {
            set_status("The selected review entry is not a verified extension-copy option.");
            return;
        }
        const auto proposal_index = *entries_model_[entry_index].extension_proposal_index;
        if (proposal_index >= extension_copy_plan_->proposals.size()) {
            set_status("The selected extension-copy option is no longer available.");
            return;
        }
        const auto& proposal = extension_copy_plan_->proposals[proposal_index];
        if (!proposal.profile_compliant || proposal.output_bytes != copy_bytes_.size() ||
            proposal.output_sha256_hex.size() != 64U) {
            set_status("The selected option no longer matches the independently verified candidate metadata.");
            return;
        }
        std::string error;
        const auto output = choose_extension_copy_path(*selected_file_, proposal.output_extension, error);
        if (!error.empty()) set_status(error);
        if (!output) return;
        if (same_local_path(*selected_file_, *output)) {
            set_status("The source path cannot be used as the output. Choose a new filename; the source is never replaced.");
            return;
        }
        std::string output_extension;
        const auto selected_extension = path_component_utf8(*output, true);
        if (!normalized_extension(selected_extension, output_extension) ||
            output_extension != proposal.output_extension) {
            set_status("Choose a new output filename ending in the independently verified ." + proposal.output_extension + " extension.");
            return;
        }
        if (!write_new_upload_copy(*output, copy_bytes_, error)) {
            set_status(error);
            return;
        }
        wipe_sensitive_bytes(copy_bytes_);
        const auto output_name = safe_display(path_component_utf8(*output, false));
        candidates_->copy_label(("Verified byte-for-byte copy saved as a new file: " + output_name +
                                 ". The selected source was not modified.").c_str());
        set_status("Verified byte-for-byte extension copy saved to a new file. The source was not modified.");
        update_save_button();
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::open_manifest: open_manifest(); break;
        case Action::choose_file: choose_local_file(); break;
        case Action::evaluate: start_evaluation(); break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                cancel_->deactivate();
                set_status("Cancellation requested. The bounded file read and inspection are stopping; no file is modified.");
            }
            break;
        case Action::clear:
            loading_manifest_ = true;
            manifest_->value("");
            loading_manifest_ = false;
            selected_file_.reset();
            source_label_->copy_label("No local file selected; manifest caller facts will be used.");
            clear_result();
            set_status("Manifest, selected local file, and results cleared. No source file was modified.");
            break;
        case Action::save_copy: save_selected_copy(); break;
        case Action::view_changed:
            page_index_ = 0U;
            render_entries();
            break;
        case Action::selection_changed: show_selected_entry(); break;
        case Action::previous_page:
            if (page_index_ > 0U) --page_index_;
            render_entries();
            break;
        case Action::next_page:
            if (page_index_ + 1U < page_count()) ++page_index_;
            render_entries();
            break;
        }
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Multiline_Input* manifest_{};
    Fl_Box* source_label_{};
    Fl_Multiline_Output* summary_{};
    Fl_Multiline_Output* detail_{};
    Fl_Browser* entries_{};
    Fl_Box* status_{};
    Fl_Box* candidates_{};
    Fl_Box* page_label_{};
    Fl_Choice* view_{};
    Fl_Button* open_{};
    Fl_Button* choose_file_{};
    Fl_Button* evaluate_{};
    Fl_Button* cancel_{};
    Fl_Button* clear_{};
    Fl_Button* save_copy_{};
    Fl_Button* previous_{};
    Fl_Button* next_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    std::optional<upload::UploadDoctorReport> report_;
    std::optional<upload::UploadDoctorExtensionCopyPlan> extension_copy_plan_;
    std::optional<std::filesystem::path> selected_file_;
    std::string report_evidence_source_;
    std::string copy_bytes_;
    std::vector<ReviewEntry> entries_model_;
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    std::size_t page_index_{};
    bool loading_manifest_{};
    bool busy_{};
    bool poll_scheduled_{};
};

UploadDoctorWorkspace::UploadDoctorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

UploadDoctorWorkspace::~UploadDoctorWorkspace() = default;

} // namespace nudglet::desktop
