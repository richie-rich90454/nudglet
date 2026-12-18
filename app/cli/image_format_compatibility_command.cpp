// SPDX-License-Identifier: GPL-3.0-only
#include "image_format_compatibility_command.h"

#include "nudglet/diagnostics/image_format_compatibility_doctor.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixdesc.h>
#include <libavutil/version.h>
}

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using nlohmann::json;
using namespace nudglet::diagnostics;

struct FormatProbe {
    ImageFormatKind format;
    const char* decoder_name;
    const char* encoder_name;
};

constexpr std::array<FormatProbe, 6U> kProbes{{
    {ImageFormatKind::jpeg, "mjpeg", "mjpeg"},
    {ImageFormatKind::png, "png", "png"},
    {ImageFormatKind::webp, "webp", "libwebp"},
    {ImageFormatKind::tiff, "tiff", "tiff"},
    {ImageFormatKind::gif, "gif", "gif"},
    {ImageFormatKind::svg, "svg", ""},
}};

[[nodiscard]] bool has_comma_list_value(const char* values, std::string_view expected) noexcept {
    if (values == nullptr || expected.empty()) return false;
    const std::string_view list(values);
    std::size_t offset = 0U;
    while (offset <= list.size()) {
        const auto separator = list.find(',', offset);
        const auto end = separator == std::string_view::npos ? list.size() : separator;
        if (list.substr(offset, end - offset) == expected) return true;
        if (separator == std::string_view::npos) break;
        offset = separator + 1U;
    }
    return false;
}

[[nodiscard]] ImageFormatEngineAvailability query_iso_bmff_still_image_engine(ImageFormatKind format) {
    ImageFormatEngineAvailability engine;
    engine.format = format;
    engine.engine_name = "FFmpeg ISO BMFF still-image reader";
    engine.encoder = ImageEngineStatus::unavailable;
    const AVInputFormat* demuxer = av_find_input_format("mov");
    const bool container_available = demuxer != nullptr &&
        has_comma_list_value(demuxer->name, "mov") &&
        (format == ImageFormatKind::avif
             ? has_comma_list_value(demuxer->extensions, "avif")
             : (has_comma_list_value(demuxer->extensions, "heic") ||
                has_comma_list_value(demuxer->extensions, "heif")));
    bool codec_available = false;
    if (format == ImageFormatKind::avif) {
        codec_available = avcodec_find_decoder(AV_CODEC_ID_AV1) != nullptr;
    } else {
        constexpr std::array candidate_codecs{AV_CODEC_ID_HEVC, AV_CODEC_ID_AV1,
                                              AV_CODEC_ID_VP9, AV_CODEC_ID_H264};
        codec_available = std::any_of(candidate_codecs.begin(), candidate_codecs.end(), [](AVCodecID codec) {
            return avcodec_find_decoder(codec) != nullptr;
        });
    }
    engine.decoder = container_available && codec_available
                         ? ImageEngineStatus::available : ImageEngineStatus::unavailable;
    engine.decoder_preserves_color_profiles = false;
    engine.explanation = container_available && codec_available
        ? "FFmpeg exposes the matching still-image brand and at least one compatible codec. Actual first-frame decoding is attempted for this input; listed codecs do not prove every file is supported. No conversion or encoding is provided."
        : "The linked FFmpeg build is missing the matching HEIF/AVIF still-image demuxer extension or a compatible codec; payload pixels cannot be decoded here.";
    return engine;
}

[[nodiscard]] ImageFormatEngineAvailability query_engine(ImageFormatKind format) {
    ImageFormatEngineAvailability engine;
    engine.format = format;
    engine.engine_name = "FFmpeg";
    engine.explanation = "Runtime FFmpeg codec registry; this reports codec availability, not a Nudglet conversion operation.";

    if (format == ImageFormatKind::heif || format == ImageFormatKind::avif) {
        return query_iso_bmff_still_image_engine(format);
    }

    const auto probe = std::find_if(kProbes.begin(), kProbes.end(), [format](const FormatProbe& candidate) {
        return candidate.format == format;
    });
    if (probe == kProbes.end()) {
        engine.decoder = ImageEngineStatus::unknown;
        engine.encoder = ImageEngineStatus::unknown;
        engine.explanation = "No format-specific FFmpeg capability probe is configured for this optional format.";
        return engine;
    }

    const AVCodec* decoder = avcodec_find_decoder_by_name(probe->decoder_name);
    engine.decoder = decoder == nullptr ? ImageEngineStatus::unavailable : ImageEngineStatus::available;
    const AVCodec* encoder = probe->encoder_name[0] == '\0'
                                 ? nullptr
                                 : avcodec_find_encoder_by_name(probe->encoder_name);
    engine.encoder = encoder == nullptr ? ImageEngineStatus::unavailable : ImageEngineStatus::available;

    const auto inspect_pixel_formats = [](const AVCodec* codec, std::vector<std::uint16_t>& depths,
                                          std::optional<bool>& supports_alpha) {
        if (codec == nullptr) return;
        const AVPixelFormat* pixel_formats = nullptr;
        int pixel_format_count = 0;
#if LIBAVCODEC_VERSION_MAJOR >= 61
        const void* supported_formats = nullptr;
        if (avcodec_get_supported_config(nullptr, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0U, &supported_formats,
                                        &pixel_format_count) != 0 ||
            supported_formats == nullptr) {
            return;
        }
        pixel_formats = static_cast<const AVPixelFormat*>(supported_formats);
#else
        pixel_formats = codec->pix_fmts;
        if (pixel_formats == nullptr) return;
        pixel_format_count = 256;
#endif
        bool alpha = false;
        for (int index = 0; index < pixel_format_count && pixel_formats[index] != AV_PIX_FMT_NONE; ++index) {
            const auto* descriptor = av_pix_fmt_desc_get(pixel_formats[index]);
            if (descriptor == nullptr) continue;
            alpha = alpha || (descriptor->flags & AV_PIX_FMT_FLAG_ALPHA) != 0U;
            for (std::size_t component = 0U; component < descriptor->nb_components; ++component) {
                const auto depth = descriptor->comp[component].depth;
                if (depth > 0 && depth <= 64) {
                    const auto converted = static_cast<std::uint16_t>(depth);
                    if (std::find(depths.begin(), depths.end(), converted) == depths.end()) {
                        depths.push_back(converted);
                    }
                }
            }
        }
        std::sort(depths.begin(), depths.end());
        supports_alpha = alpha;
    };

    std::optional<bool> decoder_alpha;
    std::optional<bool> encoder_alpha;
    inspect_pixel_formats(decoder, engine.decoder_supported_bit_depths, decoder_alpha);
    inspect_pixel_formats(encoder, engine.encoder_supported_bit_depths, encoder_alpha);
    // Nudglet's current image decoder exports RGB and an optional alpha plane. It does not carry
    // embedded ICC profiles into the decoded raster. The encoder receives pixels without profile
    // metadata, so neither path preserves those profiles.
    engine.decoder_preserves_color_profiles = false;
    engine.encoder_preserves_color_profiles = false;
    engine.decoder_preserves_transparency = decoder_alpha;
    engine.encoder_preserves_transparency = encoder_alpha;
    return engine;
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::optional<std::string> read_bounded_image(const std::filesystem::path& path) {
    constexpr std::size_t maximum_bytes = kImageFormatCompatibilityMaximumInputBytes;
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return std::nullopt;
    BY_HANDLE_FILE_INFORMATION before{};
    LARGE_INTEGER size{};
    const bool valid = GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &before) != 0 &&
                       (before.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
                       GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
                       static_cast<std::uint64_t>(size.QuadPart) <= maximum_bytes;
    if (!valid) {
        CloseHandle(file);
        return std::nullopt;
    }
    std::string bytes;
    try {
        bytes.resize(static_cast<std::size_t>(size.QuadPart));
    } catch (...) {
        CloseHandle(file);
        return std::nullopt;
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD read_count = 0U;
        if (ReadFile(file, bytes.data() + offset, count, &read_count, nullptr) == 0 || read_count == 0U) {
            CloseHandle(file);
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(read_count);
    }
    char trailing{};
    DWORD trailing_count = 0U;
    const bool unchanged = ReadFile(file, &trailing, 1U, &trailing_count, nullptr) != 0 && trailing_count == 0U;
    CloseHandle(file);
    return unchanged ? std::optional<std::string>{std::move(bytes)} : std::nullopt;
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) return std::nullopt;
    struct stat before {};
    if (::fstat(descriptor, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size <= 0 ||
        static_cast<std::uint64_t>(before.st_size) > maximum_bytes) {
        ::close(descriptor);
        return std::nullopt;
    }
    std::string bytes;
    try {
        bytes.resize(static_cast<std::size_t>(before.st_size));
    } catch (...) {
        ::close(descriptor);
        return std::nullopt;
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = std::min<std::size_t>(bytes.size() - offset, 1U << 20U);
        const auto read_count = ::read(descriptor, bytes.data() + offset, count);
        if (read_count < 0 && errno == EINTR) continue;
        if (read_count <= 0) {
            ::close(descriptor);
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(read_count);
    }
    char trailing{};
    ssize_t trailing_count = 0;
    do {
        trailing_count = ::read(descriptor, &trailing, 1U);
    } while (trailing_count < 0 && errno == EINTR);
    struct stat after {};
    const bool unchanged = trailing_count == 0 && ::fstat(descriptor, &after) == 0 &&
                           after.st_size == before.st_size && after.st_dev == before.st_dev &&
                           after.st_ino == before.st_ino;
    ::close(descriptor);
    return unchanged ? std::optional<std::string>{std::move(bytes)} : std::nullopt;
#endif
}

[[nodiscard]] json optional_json(const std::optional<bool>& value) {
    return value ? json(*value) : json(nullptr);
}

[[nodiscard]] bool uses_primary_item_properties(ImageFormatKind format) noexcept {
    return format == ImageFormatKind::heif || format == ImageFormatKind::avif;
}

[[nodiscard]] json to_json(const ImageFormatCompatibilityReport& report) {
    json findings = json::array();
    for (const auto& item : report.findings) {
        findings.push_back({{"severity", to_string(item.severity)},
                            {"code", to_string(item.code)},
                            {"message", item.message}});
    }
    json primary_item_properties = nullptr;
    if (uses_primary_item_properties(report.container)) {
        const auto icc_fact = report.embedded_color_profile_present == true
            ? "ICC profile identified by the primary item's prof/rICC color property; profile bytes and conformance were not validated."
            : report.embedded_color_profile_present == false
                ? "No ICC profile was identified in the inspected primary-item properties."
                : "ICC profile presence is unknown because the inspected color property was unsupported or unavailable.";
        const auto alpha_evidence = report.transparency_present == true
            ? "Explicit alpha-channel evidence was reported by the primary item's pixi channel descriptors; pixel opacity was not inspected."
            : "No explicit alpha-channel evidence was reported by the supported primary-item scan; nclx color information is not used to infer alpha.";
        primary_item_properties = {
            {"width", report.width ? json(*report.width) : json(nullptr)},
            {"height", report.height ? json(*report.height) : json(nullptr)},
            {"uniform_channel_depth_bits", report.bit_depth ? json(*report.bit_depth) : json(nullptr)},
            {"uniform_channel_depth_available", report.bit_depth.has_value()},
            {"icc_profile_present", optional_json(report.embedded_color_profile_present)},
            {"icc_profile_fact", icc_fact},
            {"alpha_channel_evidence", alpha_evidence},
            {"property_scan_complete", report.metadata_scan_complete},
        };
    }
    return {{"schema_version", 1},
            {"input_bytes", report.input_bytes},
            {"container", to_string(report.container)},
            {"width", report.width ? json(*report.width) : json(nullptr)},
            {"height", report.height ? json(*report.height) : json(nullptr)},
            {"bits_per_sample", report.bit_depth ? json(*report.bit_depth) : json(nullptr)},
            {"format_supports_embedded_color_profiles", report.format_supports_embedded_color_profiles},
            {"embedded_color_profile_present", optional_json(report.embedded_color_profile_present)},
            {"format_supports_transparency", report.format_supports_transparency},
            {"transparency_present", optional_json(report.transparency_present)},
            {"metadata_scope", uses_primary_item_properties(report.container)
                                   ? "primary_item_properties" : "container_header_metadata"},
            {"primary_item_properties", std::move(primary_item_properties)},
            {"metadata_scan_complete", report.metadata_scan_complete},
            {"payload_decoded", report.payload_decoded},
            {"payload_decode_status", to_string(report.payload_decode_status)},
            {"decoded_dimensions_match", optional_json(report.decoded_dimensions_match)},
            {"chunks_examined", report.chunks_examined},
            {"engine", {{"format", to_string(report.engine.format)},
                        {"decoder", to_string(report.engine.decoder)},
                        {"encoder", to_string(report.engine.encoder)},
                        {"decoder_preserves_color_profiles", optional_json(report.engine.decoder_preserves_color_profiles)},
                        {"decoder_preserves_transparency", optional_json(report.engine.decoder_preserves_transparency)},
                        {"encoder_preserves_color_profiles", optional_json(report.engine.encoder_preserves_color_profiles)},
                        {"encoder_preserves_transparency", optional_json(report.engine.encoder_preserves_transparency)},
                        {"decoder_supported_bit_depths", report.engine.decoder_supported_bit_depths},
                        {"encoder_supported_bit_depths", report.engine.encoder_supported_bit_depths},
                        {"engine_name", report.engine.engine_name},
                        {"explanation", report.engine.explanation}}},
            {"findings", std::move(findings)}};
}

[[nodiscard]] bool has_warning(const ImageFormatCompatibilityReport& report) {
    return std::any_of(report.findings.begin(), report.findings.end(), [](const ImageCompatibilityFinding& item) {
        return item.severity != ImageCompatibilitySeverity::information;
    });
}

struct ImageFormatCompatibilityCliState {
    std::string input_path;
    bool as_json{};
};

} // namespace

void register_image_format_compatibility_command(CLI::App* image_app, int& operation_exit_code) {
    auto* command = image_app->add_subcommand(
        "compatibility", "Inspect supported image headers and installed FFmpeg format capabilities.");
    // CLI11 stores references to these targets, so the state must outlive this registration function.
    auto state = std::make_shared<ImageFormatCompatibilityCliState>();
    command->add_option("file", state->input_path, "Explicitly selected local image file.")->required();
    command->add_flag("--json", state->as_json, "Write a structured JSON report.");
    command->callback([state, &operation_exit_code]() {
        auto& input_path = state->input_path;
        auto& as_json = state->as_json;
        const auto bytes = read_bounded_image(path_from_utf8(input_path));
        if (!bytes) {
            if (as_json) {
                std::cout << json{{"error", {{"code", "io_error"},
                                              {"message", "The selected image could not be read as a bounded ordinary file."}}}}.dump(2)
                          << '\n';
            } else {
                std::cerr << "The selected image could not be read as a bounded ordinary file.\n";
            }
            operation_exit_code = 2;
            return;
        }

        ImageFormatCompatibilityOptions options;
        options.decode_payload = true;
        for (const auto& probe : kProbes) options.engines.push_back(query_engine(probe.format));
        options.engines.push_back(query_engine(ImageFormatKind::heif));
        options.engines.push_back(query_engine(ImageFormatKind::avif));
        const auto inspected = inspect_image_format_compatibility(*bytes, options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&inspected)) {
            if (as_json) {
                std::cout << json{{"error", {{"code", nudglet::to_string(error->code)},
                                              {"message", error->message}}}}.dump(2) << '\n';
            } else {
                std::cerr << error->message << '\n';
            }
            operation_exit_code = 2;
            return;
        }
        const auto& report = std::get<ImageFormatCompatibilityReport>(inspected);
        if (as_json) {
            std::cout << to_json(report).dump(2) << '\n';
        } else {
            std::cout << "Container: " << to_string(report.container) << '\n';
            const bool primary_item = uses_primary_item_properties(report.container);
            if (report.width && report.height) {
                std::cout << (primary_item ? "Primary item dimensions: " : "Dimensions: ")
                          << *report.width << 'x' << *report.height << '\n';
            }
            if (report.bit_depth) {
                std::cout << (primary_item ? "Primary item uniform channel depth: " : "Bits per sample: ")
                          << *report.bit_depth << (primary_item ? " bits per channel\n" : "\n");
            } else if (primary_item) {
                std::cout << "Primary item uniform channel depth: not available from the supported property scan\n";
            }
            std::cout << "Format supports embedded color profiles: "
                      << (report.format_supports_embedded_color_profiles ? "yes" : "no") << '\n';
            std::cout << "Embedded color profile: ";
            if (report.embedded_color_profile_present) std::cout << (*report.embedded_color_profile_present ? "present" : "not detected") << '\n';
            else std::cout << "unknown\n";
            if (primary_item) {
                if (report.embedded_color_profile_present == true) {
                    std::cout << "ICC profile fact: detected through a primary-item prof/rICC property; profile bytes and conformance were not validated.\n";
                } else if (report.embedded_color_profile_present == false) {
                    std::cout << "ICC profile fact: not detected in inspected primary-item properties.\n";
                } else {
                    std::cout << "ICC profile fact: unknown because the supported scan could not classify the color property.\n";
                }
                std::cout << "Alpha-channel evidence: ";
                if (report.transparency_present == true) {
                    std::cout << "explicitly identified in primary-item pixi channel descriptors; pixel opacity was not inspected.\n";
                } else {
                    std::cout << "not established by the supported scan; nclx color information does not establish alpha.\n";
                }
            } else {
                std::cout << "Transparency: ";
                if (report.transparency_present) std::cout << (*report.transparency_present ? "supported and present" : "not detected") << '\n';
                else std::cout << "unknown\n";
            }
            std::cout << "Metadata scan: " << (report.metadata_scan_complete ? "complete within supported scope" : "limited") << '\n';
            std::cout << "Payload decode: " << to_string(report.payload_decode_status);
            if (report.decoded_dimensions_match) {
                std::cout << "; container dimensions " << (*report.decoded_dimensions_match ? "match" : "differ from")
                          << " the decoded frame";
            }
            std::cout << ". Animated content and later TIFF pages are not fully decoded.\n";
            std::cout << "Runtime engine: " << (report.engine.engine_name.empty() ? "unknown" : report.engine.engine_name)
                      << "; decoder " << to_string(report.engine.decoder) << "; encoder " << to_string(report.engine.encoder) << '\n';
            for (const auto& finding : report.findings) {
                std::cout << '[' << to_string(finding.severity) << "] " << finding.message << '\n';
            }
        }
        if (report.container == ImageFormatKind::unknown || !report.metadata_scan_complete || has_warning(report)) {
            operation_exit_code = 1;
        }
    });
}
