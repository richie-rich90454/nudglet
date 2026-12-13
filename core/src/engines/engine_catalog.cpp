// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/engines/engine_catalog.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::engines {
namespace {

using Json = nlohmann::json;

constexpr std::size_t kMaximumCatalogStringBytes = 4'096U;
constexpr std::size_t kMaximumLicenseTextBytes = 1U << 20U;
constexpr std::size_t kMaximumDependencies = 1'024U;
constexpr std::size_t kMaximumCapabilities = 1'024U;

[[nodiscard]] EngineManagerError invalid(std::string message) {
    return {EngineManagerErrorCode::invalid_request, std::move(message)};
}

[[nodiscard]] bool has_only_keys(const Json& object, std::initializer_list<std::string_view> keys) {
    if (!object.is_object()) return false;
    for (const auto& [name, value] : object.items()) {
        static_cast<void>(value);
        bool known = false;
        for (const auto key : keys) {
            if (name == key) {
                known = true;
                break;
            }
        }
        if (!known) return false;
    }
    return true;
}

[[nodiscard]] bool read_string(const Json& object, std::string_view key, std::string& output,
                               std::size_t maximum_bytes = kMaximumCatalogStringBytes) {
    const auto name = std::string(key);
    if (!object.contains(name) || !object.at(name).is_string()) return false;
    output = object.at(name).get<std::string>();
    return !output.empty() && output.size() <= maximum_bytes && output.find('\0') == std::string::npos;
}

[[nodiscard]] bool read_optional_string(const Json& object, std::string_view key,
                                         std::optional<std::string>& output,
                                         std::size_t maximum_bytes = kMaximumCatalogStringBytes) {
    const auto name = std::string(key);
    if (!object.contains(name) || object.at(name).is_null()) {
        output.reset();
        return true;
    }
    std::string value;
    if (!read_string(object, key, value, maximum_bytes)) return false;
    output = std::move(value);
    return true;
}

[[nodiscard]] bool read_uint64(const Json& object, std::string_view key, std::uint64_t& output) {
    const auto name = std::string(key);
    if (!object.contains(name)) return false;
    const auto& value = object.at(name);
    if (value.is_number_unsigned()) {
        output = value.get<std::uint64_t>();
        return true;
    }
    if (value.is_number_integer()) {
        const auto signed_value = value.get<std::int64_t>();
        if (signed_value < 0) return false;
        output = static_cast<std::uint64_t>(signed_value);
        return true;
    }
    return false;
}

[[nodiscard]] bool read_optional_uint64(const Json& object, std::string_view key,
                                        std::optional<std::uint64_t>& output) {
    const auto name = std::string(key);
    if (!object.contains(name) || object.at(name).is_null()) {
        output.reset();
        return true;
    }
    std::uint64_t value{};
    if (!read_uint64(object, key, value)) return false;
    output = value;
    return true;
}

[[nodiscard]] std::optional<EngineKind> parse_kind(std::string_view value) {
    for (const auto candidate : {EngineKind::tesseract, EngineKind::ocr_language_pack,
                                 EngineKind::ffmpeg, EngineKind::whisper_cpp,
                                 EngineKind::opencv_extensions, EngineKind::onnx_runtime,
                                 EngineKind::local_ai_model, EngineKind::other}) {
        if (to_string(candidate) == value) return candidate;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<EnginePlatform> parse_platform(std::string_view value) {
    for (const auto candidate : {EnginePlatform::windows_x64, EnginePlatform::windows_arm64,
                                 EnginePlatform::macos_x64, EnginePlatform::macos_arm64,
                                 EnginePlatform::linux_x64, EnginePlatform::linux_arm64}) {
        if (to_string(candidate) == value) return candidate;
    }
    return std::nullopt;
}

[[nodiscard]] bool parse_license(const Json& value, std::optional<EngineLicense>& output) {
    if (value.is_null()) {
        output.reset();
        return true;
    }
    if (!has_only_keys(value, {"identifier", "display_name", "full_text", "information_url"})) return false;
    EngineLicense license;
    if (!read_string(value, "identifier", license.identifier, 256U) ||
        !read_string(value, "display_name", license.display_name, 512U) ||
        !read_optional_string(value, "full_text", license.full_text, kMaximumLicenseTextBytes) ||
        !read_optional_string(value, "information_url", license.information_url, 2'048U)) return false;
    output = std::move(license);
    return true;
}

[[nodiscard]] bool parse_dependencies(const Json& value,
                                      std::optional<std::vector<EngineDependency>>& output) {
    if (value.is_null()) {
        output.reset();
        return true;
    }
    if (!value.is_array() || value.size() > kMaximumDependencies) return false;
    std::vector<EngineDependency> dependencies;
    dependencies.reserve(value.size());
    for (const auto& item : value) {
        if (!has_only_keys(item, {"engine_id", "exact_version"})) return false;
        EngineDependency dependency;
        if (!read_string(item, "engine_id", dependency.engine_id, 128U) ||
            !read_optional_string(item, "exact_version", dependency.exact_version, 128U)) return false;
        dependencies.push_back(std::move(dependency));
    }
    output = std::move(dependencies);
    return true;
}

template <typename Enum, typename Parser>
[[nodiscard]] bool parse_enum_array(const Json& value, std::optional<std::vector<Enum>>& output,
                                    Parser parser, std::size_t maximum) {
    if (value.is_null()) {
        output.reset();
        return true;
    }
    if (!value.is_array() || value.size() > maximum) return false;
    std::vector<Enum> entries;
    entries.reserve(value.size());
    for (const auto& item : value) {
        if (!item.is_string()) return false;
        const auto parsed = parser(item.get_ref<const std::string&>());
        if (!parsed) return false;
        entries.push_back(*parsed);
    }
    output = std::move(entries);
    return true;
}

[[nodiscard]] bool parse_string_array(const Json& value, std::optional<std::vector<std::string>>& output) {
    if (value.is_null()) {
        output.reset();
        return true;
    }
    if (!value.is_array() || value.size() > kMaximumCapabilities) return false;
    std::vector<std::string> entries;
    entries.reserve(value.size());
    for (const auto& item : value) {
        if (!item.is_string()) return false;
        auto capability = item.get<std::string>();
        if (capability.empty() || capability.size() > 256U || capability.find('\0') != std::string::npos) return false;
        entries.push_back(std::move(capability));
    }
    output = std::move(entries);
    return true;
}

[[nodiscard]] bool parse_checksum(const Json& value, std::optional<EngineChecksum>& output) {
    if (value.is_null()) {
        output.reset();
        return true;
    }
    if (!has_only_keys(value, {"algorithm", "hexadecimal_digest"})) return false;
    EngineChecksum checksum;
    if (!read_string(value, "algorithm", checksum.algorithm, 32U) ||
        !read_string(value, "hexadecimal_digest", checksum.hexadecimal_digest, 128U)) return false;
    output = std::move(checksum);
    return true;
}

[[nodiscard]] bool parse_signature(const Json& value, std::optional<EngineSignatureMetadata>& output) {
    if (value.is_null()) {
        output.reset();
        return true;
    }
    if (!has_only_keys(value, {"format", "expected_signer", "expected_key_id", "signature_sha256"})) return false;
    EngineSignatureMetadata signature;
    if (!read_string(value, "format", signature.format, 128U) ||
        !read_string(value, "expected_signer", signature.expected_signer, 512U) ||
        !read_optional_string(value, "expected_key_id", signature.expected_key_id, 256U) ||
        !read_optional_string(value, "signature_sha256", signature.signature_sha256, 128U)) return false;
    output = std::move(signature);
    return true;
}

[[nodiscard]] bool parse_engine(const Json& value, EngineMetadata& engine) {
    if (!has_only_keys(value, {"id", "kind", "display_name", "description", "version",
                               "package_size_bytes", "installed_size_bytes", "license", "dependencies",
                               "supported_platforms", "capabilities", "checksum", "signature"})) return false;
    std::string kind;
    if (!read_string(value, "id", engine.id, 128U) || !read_string(value, "kind", kind, 64U) ||
        !read_string(value, "display_name", engine.display_name, 256U)) return false;
    const auto parsed_kind = parse_kind(kind);
    if (!parsed_kind) return false;
    engine.kind = *parsed_kind;
    if (!read_optional_string(value, "description", engine.description) ||
        !read_optional_string(value, "version", engine.version, 128U) ||
        !read_optional_uint64(value, "package_size_bytes", engine.package_size_bytes) ||
        !read_optional_uint64(value, "installed_size_bytes", engine.installed_size_bytes)) return false;
    if (value.contains("license") && !parse_license(value.at("license"), engine.license)) return false;
    if (value.contains("dependencies") && !parse_dependencies(value.at("dependencies"), engine.dependencies)) return false;
    if (value.contains("supported_platforms") &&
        !parse_enum_array(value.at("supported_platforms"), engine.supported_platforms,
                          parse_platform, 64U)) return false;
    if (value.contains("capabilities") && !parse_string_array(value.at("capabilities"), engine.capabilities)) return false;
    if (value.contains("checksum") && !parse_checksum(value.at("checksum"), engine.checksum)) return false;
    if (value.contains("signature") && !parse_signature(value.at("signature"), engine.signature)) return false;
    return true;
}

} // namespace

EngineManagerResult<std::vector<EngineMetadata>> decode_engine_catalog_json(std::string_view catalog_json) {
    if (catalog_json.empty() || catalog_json.size() > kEngineCatalogMaximumBytes) {
        return invalid("The local engine catalog is empty or exceeds its size limit.");
    }
    try {
        const auto document = Json::parse(catalog_json.begin(), catalog_json.end(), nullptr, true, false);
        if (!has_only_keys(document, {"format_version", "engines"}) || document.size() != 2U ||
            !document.contains("format_version") || !document.contains("engines") ||
            !document.at("engines").is_array() || document.at("engines").size() > kEngineCatalogMaximumEntries) {
            return invalid("The local engine catalog has an unsupported or oversized structure.");
        }
        std::uint64_t version{};
        if (!read_uint64(document, "format_version", version) || version != 1U) {
            return invalid("The local engine catalog format version is unsupported.");
        }
        std::vector<EngineMetadata> entries;
        entries.reserve(document.at("engines").size());
        for (const auto& encoded : document.at("engines")) {
            EngineMetadata entry;
            if (!parse_engine(encoded, entry)) {
                return invalid("A local engine catalog entry is malformed or contains an unknown field.");
            }
            entries.push_back(std::move(entry));
        }
        return entries;
    } catch (const Json::exception&) {
        return invalid("The local engine catalog is not valid bounded UTF-8 JSON.");
    } catch (...) {
        return EngineManagerError{EngineManagerErrorCode::internal_error,
                                  "The local engine catalog could not be parsed safely."};
    }
}

} // namespace nudglet::engines
