// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/image_color_profile_doctor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <zlib.h>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kIccHeaderBytes = 128U;
constexpr std::size_t kIccTagRecordBytes = 12U;
constexpr std::uint32_t kMaximumIccTags = 10'000U;
constexpr std::size_t kIoChunkBytes = 64U << 10U;

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError unsupported(std::string message) {
    return {OperationErrorCode::unsupported, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "ICC color conversion was cancelled."};
}

[[nodiscard]] OperationError extraction_cancelled() {
    return {OperationErrorCode::cancelled, "Embedded ICC profile extraction was cancelled."};
}

[[nodiscard]] std::uint16_t read_u16(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes[offset]) << 8U) |
                                      static_cast<std::uint16_t>(bytes[offset + 1U]));
}

[[nodiscard]] std::uint32_t read_u32(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
    return (static_cast<std::uint32_t>(bytes[offset]) << 24U) |
           (static_cast<std::uint32_t>(bytes[offset + 1U]) << 16U) |
           (static_cast<std::uint32_t>(bytes[offset + 2U]) << 8U) |
           static_cast<std::uint32_t>(bytes[offset + 3U]);
}

[[nodiscard]] std::uint32_t read_le32(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(bytes[offset]) |
           (static_cast<std::uint32_t>(bytes[offset + 1U]) << 8U) |
           (static_cast<std::uint32_t>(bytes[offset + 2U]) << 16U) |
           (static_cast<std::uint32_t>(bytes[offset + 3U]) << 24U);
}

[[nodiscard]] std::uint16_t read_le16(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes[offset]) |
                                      (static_cast<std::uint16_t>(bytes[offset + 1U]) << 8U));
}

[[nodiscard]] std::int32_t read_s32(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
    return static_cast<std::int32_t>(read_u32(bytes, offset));
}

[[nodiscard]] double s15fixed16(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
    return static_cast<double>(read_s32(bytes, offset)) / 65536.0;
}

[[nodiscard]] bool signature_is(std::span<const std::uint8_t> bytes, std::size_t offset,
                                std::string_view signature) noexcept {
    if (offset > bytes.size() || signature.size() > bytes.size() - offset) return false;
    for (std::size_t index = 0U; index < signature.size(); ++index) {
        if (bytes[offset + index] != static_cast<std::uint8_t>(signature[index])) return false;
    }
    return true;
}

[[nodiscard]] std::string signature_text(std::span<const std::uint8_t> bytes, std::size_t offset) {
    std::string result;
    result.reserve(4U);
    for (std::size_t index = 0U; index < 4U; ++index) {
        const auto value = bytes[offset + index];
        result.push_back(value >= 0x20U && value <= 0x7EU ? static_cast<char>(value) : '?');
    }
    return result;
}

struct Tag {
    std::size_t offset{};
    std::size_t size{};
};

struct Matrix {
    std::array<double, 9U> values{};
};

struct Curve {
    enum class Kind { identity, gamma, table, parametric } kind{Kind::identity};
    double gamma{1.0};
    std::uint16_t function{};
    std::vector<double> samples;
    std::array<double, 7U> parameters{};
    std::size_t parameter_count{};

    [[nodiscard]] double evaluate(double x) const noexcept {
        x = std::clamp(x, 0.0, 1.0);
        switch (kind) {
        case Kind::identity:
            return x;
        case Kind::gamma:
            return std::pow(x, gamma);
        case Kind::table: {
            if (samples.size() <= 1U) return x;
            const double position = x * static_cast<double>(samples.size() - 1U);
            const auto left = static_cast<std::size_t>(position);
            const auto right = std::min(left + 1U, samples.size() - 1U);
            const double fraction = position - static_cast<double>(left);
            return samples[left] * (1.0 - fraction) + samples[right] * fraction;
        }
        case Kind::parametric: {
            const double g = parameters[0];
            const double a = parameters[1];
            const double b = parameters[2];
            if (function == 0U) return std::pow(x, g);
            const double c = function == 1U ? 0.0 : parameters[3];
            if (function <= 2U) {
                const double threshold = -b / a;
                return x >= threshold ? std::pow(a * x + b, g) + c : c;
            }
            const double d = parameters[4];
            if (x < d) {
                return function == 3U ? parameters[3] * x : parameters[3] * x + parameters[6];
            }
            const double offset = function == 3U ? 0.0 : parameters[5];
            return std::pow(a * x + b, g) + offset;
        }
        }
        return x;
    }

    [[nodiscard]] std::optional<double> invert(double y) const noexcept {
        if (!std::isfinite(y)) return std::nullopt;
        double low = 0.0;
        double high = 1.0;
        const double first = evaluate(low);
        const double last = evaluate(high);
        if (y < first - 1e-7 || y > last + 1e-7) return std::nullopt;
        for (std::size_t iteration = 0U; iteration < 32U; ++iteration) {
            const double middle = (low + high) * 0.5;
            if (evaluate(middle) < y) low = middle;
            else high = middle;
        }
        return (low + high) * 0.5;
    }
};

struct ParsedProfile {
    ImageColorProfileReport report;
    std::uint8_t major_version{};
    Matrix matrix;
    std::array<Curve, 3U> curves;
};

[[nodiscard]] bool invertible(const Matrix& matrix) noexcept {
    const auto& m = matrix.values;
    const double determinant = m[0] * (m[4] * m[8] - m[5] * m[7]) -
                               m[1] * (m[3] * m[8] - m[5] * m[6]) +
                               m[2] * (m[3] * m[7] - m[4] * m[6]);
    return std::isfinite(determinant) && std::abs(determinant) > 1e-10;
}

[[nodiscard]] std::optional<Matrix> inverse(const Matrix& matrix) noexcept {
    const auto& m = matrix.values;
    const double determinant = m[0] * (m[4] * m[8] - m[5] * m[7]) -
                               m[1] * (m[3] * m[8] - m[5] * m[6]) +
                               m[2] * (m[3] * m[7] - m[4] * m[6]);
    if (!std::isfinite(determinant) || std::abs(determinant) <= 1e-10) return std::nullopt;
    Matrix result;
    auto& r = result.values;
    r[0] = (m[4] * m[8] - m[5] * m[7]) / determinant;
    r[1] = (m[2] * m[7] - m[1] * m[8]) / determinant;
    r[2] = (m[1] * m[5] - m[2] * m[4]) / determinant;
    r[3] = (m[5] * m[6] - m[3] * m[8]) / determinant;
    r[4] = (m[0] * m[8] - m[2] * m[6]) / determinant;
    r[5] = (m[2] * m[3] - m[0] * m[5]) / determinant;
    r[6] = (m[3] * m[7] - m[4] * m[6]) / determinant;
    r[7] = (m[1] * m[6] - m[0] * m[7]) / determinant;
    r[8] = (m[0] * m[4] - m[1] * m[3]) / determinant;
    return result;
}

[[nodiscard]] std::array<double, 3U> multiply(const Matrix& matrix,
                                              const std::array<double, 3U>& value) noexcept {
    return {matrix.values[0] * value[0] + matrix.values[1] * value[1] + matrix.values[2] * value[2],
            matrix.values[3] * value[0] + matrix.values[4] * value[1] + matrix.values[5] * value[2],
            matrix.values[6] * value[0] + matrix.values[7] * value[1] + matrix.values[8] * value[2]};
}

[[nodiscard]] std::optional<Curve> parse_curve(std::span<const std::uint8_t> bytes,
                                               const Tag& tag) {
    const auto body = bytes.subspan(tag.offset, tag.size);
    if (body.size() < 12U) return std::nullopt;
    Curve curve;
    if (signature_is(body, 0U, "curv")) {
        const auto count = static_cast<std::size_t>(read_u32(body, 8U));
        if (count == 0U) {
            curve.kind = Curve::Kind::identity;
            return curve;
        }
        if (count == 1U) {
            if (body.size() < 14U) return std::nullopt;
            curve.kind = Curve::Kind::gamma;
            curve.gamma = static_cast<double>(read_u16(body, 12U)) / 256.0;
            if (!std::isfinite(curve.gamma) || curve.gamma <= 0.0) return std::nullopt;
            return curve;
        }
        if (count > 65'536U || count > (body.size() - 12U) / 2U) return std::nullopt;
        curve.kind = Curve::Kind::table;
        curve.samples.reserve(count);
        for (std::size_t index = 0U; index < count; ++index) {
            const double sample = static_cast<double>(read_u16(body, 12U + index * 2U)) / 65535.0;
            if (!curve.samples.empty() && sample < curve.samples.back()) return std::nullopt;
            curve.samples.push_back(sample);
        }
        return curve;
    }
    if (!signature_is(body, 0U, "para")) return std::nullopt;
    const auto function = read_u16(body, 8U);
    constexpr std::array<std::size_t, 5U> parameter_counts{1U, 3U, 4U, 5U, 7U};
    if (function >= parameter_counts.size()) return std::nullopt;
    curve.kind = Curve::Kind::parametric;
    curve.function = function;
    curve.parameter_count = parameter_counts[function];
    if (body.size() < 12U + curve.parameter_count * 4U) return std::nullopt;
    for (std::size_t index = 0U; index < curve.parameter_count; ++index) {
        curve.parameters[index] = s15fixed16(body, 12U + index * 4U);
        if (!std::isfinite(curve.parameters[index])) return std::nullopt;
    }
    if (curve.parameters[0] <= 0.0 ||
        (function > 0U && curve.parameters[1] <= 0.0)) return std::nullopt;
    double previous = curve.evaluate(0.0);
    if (!std::isfinite(previous)) return std::nullopt;
    const double first = previous;
    for (std::size_t index = 1U; index <= 256U; ++index) {
        const double current = curve.evaluate(static_cast<double>(index) / 256.0);
        if (!std::isfinite(current) || current + 1e-8 < previous) return std::nullopt;
        previous = current;
    }
    if (previous <= first) return std::nullopt;
    return curve;
}

[[nodiscard]] std::optional<std::array<double, 3U>> parse_xyz(std::span<const std::uint8_t> bytes,
                                                              const Tag& tag) {
    const auto body = bytes.subspan(tag.offset, tag.size);
    if (body.size() < 20U || !signature_is(body, 0U, "XYZ ")) return std::nullopt;
    std::array<double, 3U> xyz{s15fixed16(body, 8U), s15fixed16(body, 12U), s15fixed16(body, 16U)};
    if (!std::all_of(xyz.begin(), xyz.end(), [](double value) { return std::isfinite(value); })) return std::nullopt;
    return xyz;
}

[[nodiscard]] std::optional<ImageColorSpace> profile_color_space(std::string_view signature) noexcept {
    if (signature == "RGB ") return ImageColorSpace::rgb;
    if (signature == "GRAY") return ImageColorSpace::gray;
    if (signature == "CMYK") return ImageColorSpace::cmyk;
    if (signature == "Lab ") return ImageColorSpace::lab;
    if (signature == "YCbr") return ImageColorSpace::ycbcr;
    return std::nullopt;
}

[[nodiscard]] std::optional<ParsedProfile> parse_profile(std::span<const std::uint8_t> profile,
                                                          OperationError& error) {
    if (profile.empty() || profile.size() > kImageColorProfileMaximumProfileBytes ||
        profile.size() < kIccHeaderBytes + 4U) {
        error = invalid("The ICC profile is empty, truncated, or larger than the supported 4 MiB limit.");
        return std::nullopt;
    }
    const auto declared_size = static_cast<std::size_t>(read_u32(profile, 0U));
    if (declared_size < kIccHeaderBytes + 4U || declared_size > profile.size() ||
        !signature_is(profile, 36U, "acsp")) {
        error = invalid("The ICC profile size or required 'acsp' signature is invalid.");
        return std::nullopt;
    }
    profile = profile.first(declared_size);
    const auto tag_count = read_u32(profile, 128U);
    if (tag_count > kMaximumIccTags || tag_count > (profile.size() - 132U) / kIccTagRecordBytes) {
        error = invalid("The ICC profile tag table is truncated or exceeds the supported tag limit.");
        return std::nullopt;
    }

    ParsedProfile parsed;
    parsed.major_version = profile[8U];
    parsed.report.profile_bytes = declared_size;
    parsed.report.profile_class = signature_text(profile, 12U);
    parsed.report.data_color_space = signature_text(profile, 16U);
    parsed.report.connection_space = signature_text(profile, 20U);
    parsed.report.rendering_intent = read_u32(profile, 64U);
    parsed.report.profile_tags = tag_count;
    parsed.report.structurally_valid = true;
    if (parsed.report.rendering_intent > 3U) {
        error = invalid("The ICC profile has an unsupported rendering-intent value.");
        return std::nullopt;
    }

    std::vector<std::pair<std::string, Tag>> tags;
    tags.reserve(tag_count);
    const auto table_end = 132U + static_cast<std::size_t>(tag_count) * kIccTagRecordBytes;
    for (std::size_t index = 0U; index < tag_count; ++index) {
        const auto record = 132U + index * kIccTagRecordBytes;
        auto signature = signature_text(profile, record);
        const auto offset = static_cast<std::size_t>(read_u32(profile, record + 4U));
        const auto size = static_cast<std::size_t>(read_u32(profile, record + 8U));
        if (size < 8U || offset < table_end || offset > profile.size() || size > profile.size() - offset ||
            (offset & 3U) != 0U) {
            error = invalid("An ICC profile tag points outside the bounded profile data.");
            return std::nullopt;
        }
        if (std::any_of(tags.begin(), tags.end(), [&signature](const auto& item) { return item.first == signature; })) {
            error = invalid("The ICC profile contains a duplicate tag signature.");
            return std::nullopt;
        }
        tags.emplace_back(std::move(signature), Tag{offset, size});
    }

    const auto find_tag = [&tags](std::string_view signature) -> const Tag* {
        const auto found = std::find_if(tags.begin(), tags.end(), [signature](const auto& item) {
            return item.first == signature;
        });
        return found == tags.end() ? nullptr : &found->second;
    };
    const bool base_supported = (parsed.major_version == 2U || parsed.major_version == 4U) &&
                                parsed.report.data_color_space == "RGB " &&
                                parsed.report.connection_space == "XYZ ";
    if (!base_supported) {
        parsed.report.transform_limitation = parsed.major_version != 2U && parsed.major_version != 4U
            ? "Only ICC v2 and v4 RGB profiles with XYZ PCS can be transformed by the built-in path."
            : "Only RGB profiles with XYZ PCS can be transformed by the built-in path.";
        return parsed;
    }

    constexpr std::array<std::string_view, 3U> xyz_tags{"rXYZ", "gXYZ", "bXYZ"};
    constexpr std::array<std::string_view, 3U> trc_tags{"rTRC", "gTRC", "bTRC"};
    bool tags_supported = true;
    for (std::size_t channel = 0U; channel < 3U; ++channel) {
        const auto* xyz_tag = find_tag(xyz_tags[channel]);
        const auto* trc_tag = find_tag(trc_tags[channel]);
        if (xyz_tag == nullptr || trc_tag == nullptr) {
            tags_supported = false;
            continue;
        }
        const auto xyz = parse_xyz(profile, *xyz_tag);
        const auto curve = parse_curve(profile, *trc_tag);
        if (!xyz || !curve) {
            tags_supported = false;
            continue;
        }
        parsed.matrix.values[channel] = (*xyz)[0];
        parsed.matrix.values[3U + channel] = (*xyz)[1];
        parsed.matrix.values[6U + channel] = (*xyz)[2];
        parsed.curves[channel] = std::move(*curve);
    }
    if (!tags_supported || !invertible(parsed.matrix)) {
        parsed.report.transform_limitation = !tags_supported
            ? "The profile does not contain supported r/g/b XYZ and monotonic TRC tags; LUT and malformed transforms are unsupported."
            : "The profile's RGB-to-XYZ matrix is singular and cannot be inverted safely.";
        return parsed;
    }
    parsed.report.rgb_matrix_trc_transform_supported = true;
    return parsed;
}

[[nodiscard]] std::optional<bool> expected_space_mismatch(std::string_view profile_space,
                                                          ImageColorSpace expected) noexcept {
    const auto parsed = profile_color_space(profile_space);
    if (!parsed || expected == ImageColorSpace::unknown || expected == ImageColorSpace::other ||
        expected == ImageColorSpace::indexed) return std::nullopt;
    return *parsed != expected;
}

[[nodiscard]] std::uint8_t quantize(double value) noexcept {
    const double clipped = std::clamp(value, 0.0, 1.0);
    return static_cast<std::uint8_t>(std::lround(clipped * 255.0));
}

using OptionalProfileResult = OperationResult<std::optional<std::vector<std::uint8_t>>>;

[[nodiscard]] OperationError malformed_container(std::string message) {
    return invalid(std::move(message));
}

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> validate_extracted_profile(
    std::span<const std::uint8_t> bytes, std::size_t maximum_profile_bytes) {
    if (bytes.size() > maximum_profile_bytes || bytes.size() < kIccHeaderBytes + 4U) {
        return invalid("The embedded ICC profile is empty, truncated, or exceeds the configured profile limit.");
    }
    const auto declared_size = static_cast<std::size_t>(read_u32(bytes, 0U));
    if (declared_size < kIccHeaderBytes + 4U || declared_size > bytes.size() ||
        declared_size > maximum_profile_bytes) {
        return invalid("The embedded ICC profile declares an invalid or over-limit size.");
    }
    const auto inspection = inspect_image_color_profile(bytes.first(declared_size));
    if (std::holds_alternative<OperationError>(inspection)) {
        return std::get<OperationError>(inspection);
    }
    return std::vector<std::uint8_t>(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(declared_size));
}

[[nodiscard]] OptionalProfileResult validate_extracted_profile_optional(
    std::span<const std::uint8_t> bytes, std::size_t maximum_profile_bytes) {
    auto validated = validate_extracted_profile(bytes, maximum_profile_bytes);
    if (std::holds_alternative<OperationError>(validated)) return std::get<OperationError>(validated);
    return std::optional<std::vector<std::uint8_t>>{
        std::move(std::get<std::vector<std::uint8_t>>(validated))};
}

[[nodiscard]] OptionalProfileResult extract_jpeg_profile(std::span<const std::uint8_t> image,
                                                          std::size_t maximum_profile_bytes,
                                                          std::stop_token cancellation) {
    if (image.size() < 4U || image[0U] != 0xFFU || image[1U] != 0xD8U)
        return malformed_container("The JPEG stream has no valid start-of-image marker.");

    constexpr std::array<std::uint8_t, 11U> icc_prefix{
        'I', 'C', 'C', '_', 'P', 'R', 'O', 'F', 'I', 'L', 'E'};
    std::array<std::vector<std::uint8_t>, 256U> fragments;
    std::array<bool, 256U> seen{};
    std::uint8_t expected_count = 0U;
    bool found_profile = false;
    bool saw_frame_header = false;
    bool reached_scan = false;
    std::size_t total_profile_bytes = 0U;
    std::size_t cursor = 2U;
    while (cursor < image.size()) {
        if (cancellation.stop_requested()) return extraction_cancelled();
        if (image[cursor] != 0xFFU) return malformed_container("The JPEG marker stream is malformed.");
        while (cursor < image.size() && image[cursor] == 0xFFU) ++cursor;
        if (cursor >= image.size()) return malformed_container("The JPEG marker stream is truncated.");
        const auto marker = image[cursor++];
        if (marker == 0x00U) return malformed_container("A stuffed JPEG byte appeared outside entropy-coded data.");
        if (marker == 0xD9U) break;
        if (marker == 0xD8U || marker == 0x01U || (marker >= 0xD0U && marker <= 0xD7U)) continue;
        if (image.size() - cursor < 2U) return malformed_container("A JPEG segment length is truncated.");
        const auto segment_length = static_cast<std::size_t>(read_u16(image, cursor));
        if (segment_length < 2U || segment_length > image.size() - cursor)
            return malformed_container("A JPEG segment extends beyond the input buffer.");
        const auto data_begin = cursor + 2U;
        const auto data_length = segment_length - 2U;
        const auto segment = image.subspan(data_begin, data_length);
        const bool is_sof = (marker >= 0xC0U && marker <= 0xC3U) ||
                            (marker >= 0xC5U && marker <= 0xC7U) ||
                            (marker >= 0xC9U && marker <= 0xCBU) ||
                            (marker >= 0xCDU && marker <= 0xCFU);
        if (is_sof) {
            if (saw_frame_header || segment.size() < 6U ||
                (segment[1U] == 0U && segment[2U] == 0U) ||
                (segment[3U] == 0U && segment[4U] == 0U) || segment[5U] == 0U ||
                segment.size() != 6U + static_cast<std::size_t>(segment[5U]) * 3U)
                return malformed_container("The JPEG frame header is duplicated or malformed.");
            saw_frame_header = true;
        }
        if (marker == 0xE2U && segment.size() >= icc_prefix.size() &&
            std::equal(icc_prefix.begin(), icc_prefix.end(), segment.begin())) {
            if (segment.size() < 14U || segment[11U] != 0U)
                return malformed_container("A JPEG ICC APP2 fragment has a truncated or invalid identifier.");
            const auto sequence = segment[12U];
            const auto count = segment[13U];
            if (sequence == 0U || count == 0U || sequence > count)
                return malformed_container("A JPEG ICC APP2 fragment has an invalid sequence number.");
            if (found_profile && count != expected_count)
                return malformed_container("JPEG ICC APP2 fragments disagree about the fragment count.");
            if (seen[sequence]) return malformed_container("The JPEG contains a duplicate ICC APP2 sequence number.");
            found_profile = true;
            expected_count = count;
            seen[sequence] = true;
            const auto fragment_size = segment.size() - 14U;
            if (fragment_size > maximum_profile_bytes - total_profile_bytes)
                return invalid("The JPEG ICC profile exceeds the configured profile limit.");
            total_profile_bytes += fragment_size;
            fragments[sequence].assign(segment.begin() + 14, segment.end());
        }
        cursor += segment_length;
        if (marker == 0xDAU) {
            if (!saw_frame_header || segment.size() < 4U || segment[0U] == 0U ||
                segment.size() != 4U + static_cast<std::size_t>(segment[0U]) * 2U)
                return malformed_container("The JPEG scan header is missing a frame or is malformed.");
            reached_scan = true;
            break;
        }
    }
    if (!reached_scan) return malformed_container("The JPEG stream ended before a valid SOS scan.");
    if (!found_profile) return std::optional<std::vector<std::uint8_t>>{};
    std::vector<std::uint8_t> profile;
    profile.reserve(total_profile_bytes);
    for (std::size_t sequence = 1U; sequence <= expected_count; ++sequence) {
        if (!seen[sequence]) return malformed_container("The JPEG ICC APP2 fragment sequence is incomplete.");
        if (cancellation.stop_requested()) return extraction_cancelled();
        profile.insert(profile.end(), fragments[sequence].begin(), fragments[sequence].end());
    }
    return validate_extracted_profile_optional(profile, maximum_profile_bytes);
}

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> inflate_png_iccp(
    std::span<const std::uint8_t> compressed, std::size_t maximum_profile_bytes,
    std::stop_token cancellation) {
    if (compressed.empty()) return invalid("The PNG iCCP chunk has no compressed profile data.");
    z_stream stream{};
    if (inflateInit(&stream) != Z_OK)
        return OperationError{OperationErrorCode::internal_error, "Could not initialize bounded PNG ICC decompression."};
    struct InflateEnd {
        z_stream* stream;
        ~InflateEnd() { (void)inflateEnd(stream); }
    } end{&stream};

    std::vector<std::uint8_t> output;
    output.reserve(std::min<std::size_t>(maximum_profile_bytes, 64U << 10U));
    std::array<std::uint8_t, 16U << 10U> chunk{};
    std::size_t input_cursor = 0U;
    int status = Z_OK;
    while (status != Z_STREAM_END) {
        if (cancellation.stop_requested()) return extraction_cancelled();
        if (stream.avail_in == 0U && input_cursor < compressed.size()) {
            const auto input_size = std::min<std::size_t>(compressed.size() - input_cursor,
                                                          std::numeric_limits<uInt>::max());
            stream.next_in = const_cast<Bytef*>(compressed.data() + input_cursor);
            stream.avail_in = static_cast<uInt>(input_size);
            input_cursor += input_size;
        }
        stream.next_out = chunk.data();
        stream.avail_out = static_cast<uInt>(chunk.size());
        const auto before_in = stream.avail_in;
        status = inflate(&stream, Z_NO_FLUSH);
        const auto produced = chunk.size() - static_cast<std::size_t>(stream.avail_out);
        if (produced > maximum_profile_bytes - output.size())
            return invalid("The decompressed PNG ICC profile exceeds the configured profile limit.");
        output.insert(output.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(produced));
        if (status != Z_OK && status != Z_STREAM_END && status != Z_BUF_ERROR)
            return invalid("The PNG iCCP profile has an invalid zlib stream.");
        if (status == Z_BUF_ERROR && before_in == stream.avail_in && produced == 0U)
            return invalid("The PNG iCCP zlib stream made no progress.");
        if (status == Z_BUF_ERROR && stream.avail_in == 0U && input_cursor == compressed.size())
            return invalid("The PNG iCCP zlib stream ended before the profile was complete.");
        if (status == Z_OK && before_in == stream.avail_in && produced == 0U &&
            input_cursor == compressed.size())
            return invalid("The PNG iCCP zlib stream made no progress before completion.");
        if (status == Z_STREAM_END && (stream.avail_in != 0U || input_cursor != compressed.size()))
            return invalid("The PNG iCCP chunk contains trailing bytes after its zlib stream.");
    }
    return validate_extracted_profile(output, maximum_profile_bytes);
}

[[nodiscard]] std::optional<std::uint32_t> png_chunk_crc(std::span<const std::uint8_t> type,
                                                         std::span<const std::uint8_t> data,
                                                         std::stop_token cancellation) {
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, type.data(), static_cast<uInt>(type.size()));
    std::size_t offset = 0U;
    while (offset < data.size()) {
        if (cancellation.stop_requested()) return std::nullopt;
        const auto size = std::min(kIoChunkBytes, data.size() - offset);
        crc = crc32(crc, data.data() + offset, static_cast<uInt>(size));
        offset += size;
    }
    return static_cast<std::uint32_t>(crc);
}

[[nodiscard]] OptionalProfileResult extract_png_profile(std::span<const std::uint8_t> image,
                                                        std::size_t maximum_profile_bytes,
                                                        std::stop_token cancellation) {
    constexpr std::array<std::uint8_t, 8U> signature{137U, 80U, 78U, 71U, 13U, 10U, 26U, 10U};
    if (image.size() < signature.size() || !std::equal(signature.begin(), signature.end(), image.begin()))
        return malformed_container("The PNG signature is invalid.");
    bool saw_ihdr = false;
    bool saw_idat = false;
    bool saw_iccp = false;
    bool saw_iend = false;
    std::optional<std::vector<std::uint8_t>> profile;
    std::size_t cursor = signature.size();
    while (cursor < image.size()) {
        if (cancellation.stop_requested()) return extraction_cancelled();
        if (image.size() - cursor < 12U) return malformed_container("A PNG chunk header or CRC is truncated.");
        const auto length = static_cast<std::size_t>(read_u32(image, cursor));
        const auto type_offset = cursor + 4U;
        const auto data_offset = cursor + 8U;
        if (length > image.size() - data_offset - 4U)
            return malformed_container("A PNG chunk extends beyond the input buffer.");
        const auto type = image.subspan(type_offset, 4U);
        const auto data = image.subspan(data_offset, length);
        const auto expected_crc = read_u32(image, data_offset + length);
        const auto actual_crc = png_chunk_crc(type, data, cancellation);
        if (!actual_crc) return extraction_cancelled();
        if (*actual_crc != expected_crc) return malformed_container("A PNG chunk CRC does not match its contents.");
        const auto is_type = [type](std::string_view text) {
            return text.size() == 4U && std::equal(type.begin(), type.end(), text.begin(),
                [](std::uint8_t left, char right) { return left == static_cast<std::uint8_t>(right); });
        };
        if (!saw_ihdr && !is_type("IHDR")) return malformed_container("The PNG IHDR chunk is not first.");
        if (is_type("IHDR")) {
            if (saw_ihdr || length != 13U) return malformed_container("The PNG IHDR chunk is duplicated or malformed.");
            saw_ihdr = true;
        } else if (is_type("IDAT")) {
            if (saw_iend) return malformed_container("A PNG IDAT chunk follows IEND.");
            saw_idat = true;
        } else if (is_type("iCCP")) {
            if (saw_iccp || saw_idat || saw_iend)
                return malformed_container("The PNG iCCP chunk is duplicated or appears after image data.");
            saw_iccp = true;
            const auto name_end = std::find(data.begin(), data.end(), 0U);
            const auto name_size = static_cast<std::size_t>(name_end - data.begin());
            if (name_end == data.end() || name_size == 0U || name_size > 79U ||
                name_size + 2U >= data.size() || data[name_size + 1U] != 0U)
                return malformed_container("The PNG iCCP profile name or compression method is invalid.");
            const auto compressed = data.subspan(name_size + 2U);
            auto inflated = inflate_png_iccp(compressed, maximum_profile_bytes, cancellation);
            if (std::holds_alternative<OperationError>(inflated)) return std::get<OperationError>(inflated);
            profile = std::move(std::get<std::vector<std::uint8_t>>(inflated));
        } else if (is_type("IEND")) {
            if (length != 0U || saw_iend) return malformed_container("The PNG IEND chunk is malformed.");
            saw_iend = true;
        }
        cursor = data_offset + length + 4U;
        if (saw_iend) {
            if (cursor != image.size()) return malformed_container("The PNG has trailing bytes after IEND.");
            break;
        }
    }
    if (!saw_ihdr || !saw_idat || !saw_iend)
        return malformed_container("The PNG stream is missing a required IHDR, IDAT, or IEND chunk.");
    return profile;
}

[[nodiscard]] OptionalProfileResult extract_webp_profile(std::span<const std::uint8_t> image,
                                                          std::size_t maximum_profile_bytes,
                                                          std::stop_token cancellation) {
    if (image.size() < 12U || !signature_is(image, 0U, "RIFF") || !signature_is(image, 8U, "WEBP"))
        return malformed_container("The WebP RIFF header is invalid.");
    const auto riff_size = static_cast<std::size_t>(read_le32(image, 4U));
    if (riff_size < 4U || riff_size != image.size() - 8U)
        return malformed_container("The WebP RIFF size does not match the input buffer.");
    bool found_profile = false;
    bool found_image_data = false;
    std::vector<std::uint8_t> profile;
    std::size_t cursor = 12U;
    while (cursor < image.size()) {
        if (cancellation.stop_requested()) return extraction_cancelled();
        if (image.size() - cursor < 8U) return malformed_container("A WebP chunk header is truncated.");
        const auto length = static_cast<std::size_t>(read_le32(image, cursor + 4U));
        const auto data_offset = cursor + 8U;
        if (length > image.size() - data_offset) return malformed_container("A WebP chunk extends beyond the RIFF buffer.");
        if (signature_is(image, cursor, "VP8 ") || signature_is(image, cursor, "VP8L") ||
            signature_is(image, cursor, "ANMF"))
            found_image_data = true;
        if (signature_is(image, cursor, "ICCP")) {
            if (found_profile) return malformed_container("The WebP image contains duplicate ICCP chunks.");
            if (length > maximum_profile_bytes) return invalid("The WebP ICC profile exceeds the configured profile limit.");
            found_profile = true;
            profile.assign(image.begin() + static_cast<std::ptrdiff_t>(data_offset),
                           image.begin() + static_cast<std::ptrdiff_t>(data_offset + length));
        }
        const auto padding = length & 1U;
        if (length + padding > image.size() - data_offset)
            return malformed_container("A WebP chunk's padding byte is missing.");
        cursor = data_offset + length + padding;
    }
    if (cursor != image.size()) return malformed_container("The WebP RIFF chunks do not end at the declared boundary.");
    if (!found_image_data) return malformed_container("The WebP RIFF stream has no image-data chunk.");
    if (!found_profile) return std::optional<std::vector<std::uint8_t>>{};
    return validate_extracted_profile_optional(profile, maximum_profile_bytes);
}

[[nodiscard]] OptionalProfileResult extract_tiff_profile(std::span<const std::uint8_t> image,
                                                          std::size_t maximum_profile_bytes,
                                                          std::stop_token cancellation) {
    if (image.size() < 8U) return malformed_container("The TIFF header is truncated.");
    const bool little_endian = image[0U] == 'I' && image[1U] == 'I';
    const bool big_endian = image[0U] == 'M' && image[1U] == 'M';
    if (!little_endian && !big_endian) return malformed_container("The TIFF byte-order marker is invalid.");
    const auto read16 = [image, little_endian](std::size_t offset) {
        return little_endian ? read_le16(image, offset) : read_u16(image, offset);
    };
    const auto read32 = [image, little_endian](std::size_t offset) {
        return little_endian ? read_le32(image, offset) : read_u32(image, offset);
    };
    const auto magic = read16(2U);
    if (magic == 43U)
        return OperationError{OperationErrorCode::unsupported, "BigTIFF embedded ICC extraction is not supported."};
    if (magic != 42U) return malformed_container("The TIFF magic value is invalid.");

    std::vector<std::uint32_t> visited_ifds;
    std::uint32_t ifd_offset = read32(4U);
    if (ifd_offset == 0U) return malformed_container("The TIFF header does not point to a first IFD.");
    std::optional<std::vector<std::uint8_t>> profile;
    std::size_t total_entries = 0U;
    while (ifd_offset != 0U) {
        if (cancellation.stop_requested()) return extraction_cancelled();
        if (visited_ifds.size() >= 256U ||
            std::find(visited_ifds.begin(), visited_ifds.end(), ifd_offset) != visited_ifds.end())
            return malformed_container("The TIFF IFD chain is cyclic or exceeds its directory limit.");
        visited_ifds.push_back(ifd_offset);
        const auto directory = static_cast<std::size_t>(ifd_offset);
        if (directory > image.size() || image.size() - directory < 2U)
            return malformed_container("A TIFF IFD offset points outside the input buffer.");
        const auto entry_count = static_cast<std::size_t>(read16(directory));
        if (entry_count > (image.size() - directory - 2U) / 12U ||
            image.size() - directory - 2U - entry_count * 12U < 4U)
            return malformed_container("A TIFF IFD table is truncated.");
        total_entries += entry_count;
        if (total_entries > 100'000U)
            return malformed_container("The TIFF IFD chain exceeds the supported entry limit.");
        for (std::size_t index = 0U; index < entry_count; ++index) {
            if ((index & 0xFFU) == 0U && cancellation.stop_requested()) return extraction_cancelled();
            const auto entry = directory + 2U + index * 12U;
            if (read16(entry) != 34'675U) continue;
            if (profile) return malformed_container("The TIFF contains duplicate ICCProfile tags.");
            const auto type = read16(entry + 2U);
            const auto value_count = static_cast<std::size_t>(read32(entry + 4U));
            if (type != 7U)
                return OperationError{OperationErrorCode::unsupported,
                    "The TIFF ICCProfile tag uses a data type other than UNDEFINED."};
            if (value_count > maximum_profile_bytes)
                return invalid("The TIFF ICC profile exceeds the configured profile limit.");
            const auto value_offset = value_count <= 4U ? entry + 8U : static_cast<std::size_t>(read32(entry + 8U));
            if (value_offset > image.size() || value_count > image.size() - value_offset)
                return malformed_container("The TIFF ICCProfile tag points outside the input buffer.");
            profile.emplace(image.begin() + static_cast<std::ptrdiff_t>(value_offset),
                             image.begin() + static_cast<std::ptrdiff_t>(value_offset + value_count));
        }
        ifd_offset = read32(directory + 2U + entry_count * 12U);
    }
    if (!profile) return std::optional<std::vector<std::uint8_t>>{};
    return validate_extracted_profile_optional(*profile, maximum_profile_bytes);
}

} // namespace

OperationResult<std::optional<ImageEmbeddedIccProfile>> extract_image_embedded_icc_profile(
    std::span<const std::uint8_t> image, const ImageEmbeddedIccExtractionOptions& options,
    std::stop_token cancellation) {
    if (cancellation.stop_requested()) return extraction_cancelled();
    if (options.maximum_container_bytes == 0U ||
        options.maximum_container_bytes > kImageColorProfileMaximumContainerBytes ||
        options.maximum_profile_bytes == 0U ||
        options.maximum_profile_bytes > kImageColorProfileMaximumProfileBytes)
        return invalid("Embedded ICC extraction limits must be positive and within the 256 MiB/4 MiB hard limits.");
    if (image.size() > options.maximum_container_bytes)
        return invalid("The image container exceeds the configured extraction limit.");

    ImageEmbeddedIccContainer container{};
    OptionalProfileResult extracted = OperationError{OperationErrorCode::unsupported,
        "The image container is not a supported JPEG, PNG, WebP, or classic TIFF stream."};
    if (image.size() >= 2U && image[0U] == 0xFFU && image[1U] == 0xD8U) {
        container = ImageEmbeddedIccContainer::jpeg;
        extracted = extract_jpeg_profile(image, options.maximum_profile_bytes, cancellation);
    } else if (image.size() >= 4U && image[0U] == 137U && image[1U] == 'P' && image[2U] == 'N' && image[3U] == 'G') {
        container = ImageEmbeddedIccContainer::png;
        extracted = extract_png_profile(image, options.maximum_profile_bytes, cancellation);
    } else if (image.size() >= 12U && signature_is(image, 0U, "RIFF") && signature_is(image, 8U, "WEBP")) {
        container = ImageEmbeddedIccContainer::webp;
        extracted = extract_webp_profile(image, options.maximum_profile_bytes, cancellation);
    } else if (image.size() >= 4U && image[0U] == 'I' && image[1U] == 'I' &&
               ((image[2U] == 42U && image[3U] == 0U) || (image[2U] == 43U && image[3U] == 0U))) {
        container = ImageEmbeddedIccContainer::tiff;
        extracted = extract_tiff_profile(image, options.maximum_profile_bytes, cancellation);
    } else if (image.size() >= 4U && image[0U] == 'M' && image[1U] == 'M' &&
               ((image[2U] == 0U && image[3U] == 42U) || (image[2U] == 0U && image[3U] == 43U))) {
        container = ImageEmbeddedIccContainer::tiff;
        extracted = extract_tiff_profile(image, options.maximum_profile_bytes, cancellation);
    } else {
        return OperationError{OperationErrorCode::unsupported,
            "The image container is not a supported JPEG, PNG, WebP, or classic TIFF stream."};
    }
    if (std::holds_alternative<OperationError>(extracted)) return std::get<OperationError>(extracted);
    auto profile = std::move(std::get<std::optional<std::vector<std::uint8_t>>>(extracted));
    if (!profile) return std::optional<ImageEmbeddedIccProfile>{};
    if (cancellation.stop_requested()) return extraction_cancelled();
    return std::optional<ImageEmbeddedIccProfile>{ImageEmbeddedIccProfile{container, std::move(*profile)}};
}

OperationResult<ImageColorProfileReport>
inspect_image_color_profile(std::span<const std::uint8_t> profile,
                            std::optional<ImageColorSpace> expected_image_color_space) {
    OperationError error{OperationErrorCode::invalid_input, "The ICC profile is invalid."};
    auto parsed = parse_profile(profile, error);
    if (!parsed) return error;
    auto report = std::move(parsed->report);
    report.expected_image_color_space = expected_image_color_space;
    if (expected_image_color_space) {
        report.assignment_mismatch = expected_space_mismatch(report.data_color_space, *expected_image_color_space);
    }
    return report;
}

OperationResult<ImageColorProfileRgbResult>
convert_image_color_profile_rgb(const ImageColorProfileRgbView& image,
                                std::span<const std::uint8_t> source_profile,
                                std::span<const std::uint8_t> target_profile,
                                const ImageColorProfileTransformOptions& options,
                                std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    if (image.width == 0U || image.height == 0U ||
        image.width > options.maximum_dimension || image.height > options.maximum_dimension ||
        options.maximum_dimension == 0U || options.maximum_dimension > kImageColorProfileMaximumDimension ||
        options.maximum_pixels == 0U || options.maximum_pixels > kImageColorProfileMaximumPixels ||
        image.width > options.maximum_pixels / image.height) {
        return invalid("RGB image dimensions exceed the configured color-conversion limits.");
    }
    const auto minimum_row_bytes = static_cast<std::size_t>(image.width) * 3U;
    if (image.row_stride < minimum_row_bytes || image.row_stride > kImageColorProfileMaximumProfileBytes * 4U ||
        static_cast<std::size_t>(image.height - 1U) >
            (std::numeric_limits<std::size_t>::max() - minimum_row_bytes) / image.row_stride) {
        return invalid("The RGB row stride is invalid or overflows the image buffer.");
    }
    const auto required = static_cast<std::size_t>(image.height - 1U) * image.row_stride + minimum_row_bytes;
    if (required > image.rgb24.size() || image.rgb24.size() > kImageColorProfileMaximumRasterBytes) {
        return invalid("The RGB image buffer is truncated or exceeds the 256 MiB safety limit.");
    }

    OperationError parse_error{OperationErrorCode::invalid_input, "The source ICC profile is invalid."};
    auto source = parse_profile(source_profile, parse_error);
    if (!source) return parse_error;
    parse_error.message = "The target ICC profile is invalid.";
    auto target = parse_profile(target_profile, parse_error);
    if (!target) return parse_error;
    if (!source->report.rgb_matrix_trc_transform_supported || !target->report.rgb_matrix_trc_transform_supported) {
        return unsupported("Conversion requires both profiles to be supported RGB matrix/TRC profiles with XYZ PCS. " +
                           (source->report.transform_limitation.empty() ? std::string{} :
                            "Source: " + source->report.transform_limitation + " ") +
                           (target->report.transform_limitation.empty() ? std::string{} :
                            "Target: " + target->report.transform_limitation));
    }
    const auto target_inverse = inverse(target->matrix);
    if (!target_inverse) return unsupported("The target ICC matrix cannot be inverted safely.");

    ImageColorProfileRgbResult output;
    output.width = image.width;
    output.height = image.height;
    output.row_stride = image.row_stride;
    output.rgb24.assign(image.rgb24.begin(), image.rgb24.end());
    for (std::uint32_t row = 0U; row < image.height; ++row) {
        if ((row & 0x1FU) == 0U && cancellation.stop_requested()) return cancelled();
        const auto row_offset = static_cast<std::size_t>(row) * image.row_stride;
        for (std::uint32_t column = 0U; column < image.width; ++column) {
            const auto offset = row_offset + static_cast<std::size_t>(column) * 3U;
            const std::array<double, 3U> encoded{
                static_cast<double>(image.rgb24[offset]) / 255.0,
                static_cast<double>(image.rgb24[offset + 1U]) / 255.0,
                static_cast<double>(image.rgb24[offset + 2U]) / 255.0};
            std::array<double, 3U> linear{};
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                linear[channel] = source->curves[channel].evaluate(encoded[channel]);
                if (!std::isfinite(linear[channel])) {
                    return unsupported("The source profile transfer curve produced a non-finite sample.");
                }
            }
            const auto xyz = multiply(source->matrix, linear);
            const auto target_linear = multiply(*target_inverse, xyz);
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                if (!std::isfinite(target_linear[channel])) {
                    return unsupported("The ICC matrix transform produced a non-finite sample.");
                }
                const double target_minimum = target->curves[channel].evaluate(0.0);
                const double target_maximum = target->curves[channel].evaluate(1.0);
                if (!std::isfinite(target_minimum) || !std::isfinite(target_maximum) ||
                    target_maximum <= target_minimum) {
                    return unsupported("The target profile transfer curve cannot be inverted safely.");
                }
                if (target_linear[channel] <= target_minimum) {
                    output.rgb24[offset + channel] = 0U;
                    continue;
                }
                if (target_linear[channel] >= target_maximum) {
                    output.rgb24[offset + channel] = 255U;
                    continue;
                }
                const auto encoded_target = target->curves[channel].invert(target_linear[channel]);
                if (!encoded_target) return unsupported("The target profile transfer curve could not be inverted safely.");
                output.rgb24[offset + channel] = quantize(*encoded_target);
            }
        }
    }
    if (cancellation.stop_requested()) return cancelled();
    return output;
}

std::string_view to_string(ImageColorSpace color_space) noexcept {
    switch (color_space) {
    case ImageColorSpace::unknown: return "unknown";
    case ImageColorSpace::gray: return "gray";
    case ImageColorSpace::rgb: return "rgb";
    case ImageColorSpace::cmyk: return "cmyk";
    case ImageColorSpace::indexed: return "indexed";
    case ImageColorSpace::ycbcr: return "ycbcr";
    case ImageColorSpace::lab: return "lab";
    case ImageColorSpace::other: return "other";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
