// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/media_compatibility_doctor.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kMaxAvcSpsBytes = 4U << 10U;
constexpr std::size_t kMaxEsdsBytes = 64U << 10U;
constexpr std::uint32_t kMaximumTimingEntries = 100'000U;

struct Box {
    std::string_view type;
    std::size_t start{};
    std::size_t payload{};
    std::size_t end{};
    std::size_t header_size{};
};

struct Mp4TrackState {
    MediaTrackReport track;
    std::uint32_t media_timescale{};
    bool have_stts{};
    std::uint64_t sample_count{};
    std::uint64_t sample_duration_ticks{};
    bool has_sample_entry{};
};

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationError invalid(std::string message) {
    return error(OperationErrorCode::invalid_input, std::move(message));
}

[[nodiscard]] OperationError cancelled() {
    return error(OperationErrorCode::cancelled, "Media compatibility inspection was cancelled.");
}

[[nodiscard]] std::uint8_t u8(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint8_t>(static_cast<unsigned char>(bytes[offset]));
}

[[nodiscard]] std::uint16_t u16le(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(u8(bytes, offset)) |
                                      (static_cast<std::uint16_t>(u8(bytes, offset + 1U)) << 8U));
}

[[nodiscard]] std::uint16_t u16be(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(u8(bytes, offset)) << 8U) |
                                      static_cast<std::uint16_t>(u8(bytes, offset + 1U)));
}

[[nodiscard]] std::uint32_t u32le(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(u8(bytes, offset)) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 1U)) << 8U) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 2U)) << 16U) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 3U)) << 24U);
}

[[nodiscard]] std::uint32_t u32be(std::string_view bytes, std::size_t offset) noexcept {
    return (static_cast<std::uint32_t>(u8(bytes, offset)) << 24U) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 1U)) << 16U) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 2U)) << 8U) |
           static_cast<std::uint32_t>(u8(bytes, offset + 3U));
}

[[nodiscard]] bool fourcc(std::string_view bytes, std::size_t offset, std::string_view value) noexcept {
    return value.size() == 4U && offset <= bytes.size() && bytes.size() - offset >= 4U &&
           bytes.substr(offset, 4U) == value;
}

template <typename T, typename U>
void available(MediaProperty<T>& property, U&& value, std::string explanation = {}) {
    property.status = MediaFieldStatus::available;
    property.value = T(std::forward<U>(value));
    property.explanation = std::move(explanation);
}

template <typename T>
void unavailable(MediaProperty<T>& property, std::string explanation) {
    property.status = MediaFieldStatus::unavailable;
    property.value.reset();
    property.explanation = std::move(explanation);
}

template <typename T>
void unsupported(MediaProperty<T>& property, std::string explanation) {
    property.status = MediaFieldStatus::unsupported;
    property.value.reset();
    property.explanation = std::move(explanation);
}

template <typename T>
void not_applicable(MediaProperty<T>& property) {
    property.status = MediaFieldStatus::not_applicable;
    property.value.reset();
    property.explanation.clear();
}

void initialize_track(MediaTrackReport& track, std::size_t index, MediaStreamKind kind) {
    track.index = index;
    track.kind = kind;
    const std::string reason{"The container does not provide this field or it was not present in the inspected metadata."};
    unavailable(track.codec, reason);
    unavailable(track.profile, reason);
    unavailable(track.level, reason);
    unavailable(track.bit_depth, reason);
    unavailable(track.chroma_subsampling, reason);
    unavailable(track.frame_rate, reason);
    unavailable(track.audio_layout, reason);
    unavailable(track.subtitle_format, reason);
    unavailable(track.width, reason);
    unavailable(track.height, reason);
    unavailable(track.sample_rate_hz, reason);
    unavailable(track.channel_count, reason);

    if (kind == MediaStreamKind::video) {
        not_applicable(track.audio_layout);
        not_applicable(track.subtitle_format);
        not_applicable(track.sample_rate_hz);
        not_applicable(track.channel_count);
    } else if (kind == MediaStreamKind::audio) {
        not_applicable(track.chroma_subsampling);
        not_applicable(track.frame_rate);
        not_applicable(track.subtitle_format);
        not_applicable(track.width);
        not_applicable(track.height);
    } else if (kind == MediaStreamKind::subtitle) {
        not_applicable(track.profile);
        not_applicable(track.level);
        not_applicable(track.bit_depth);
        not_applicable(track.chroma_subsampling);
        not_applicable(track.frame_rate);
        not_applicable(track.audio_layout);
        not_applicable(track.width);
        not_applicable(track.height);
        not_applicable(track.sample_rate_hz);
        not_applicable(track.channel_count);
    }
}

[[nodiscard]] std::string audio_layout(std::uint32_t channels) {
    switch (channels) {
    case 1U: return "mono";
    case 2U: return "stereo";
    case 4U: return "quadraphonic";
    case 5U: return "5.0 surround";
    case 6U: return "5.1 surround";
    case 7U: return "6.1 surround";
    case 8U: return "7.1 surround";
    default: return std::to_string(channels) + " channels; speaker layout unspecified";
    }
}

[[nodiscard]] MediaRational reduce_rational(std::uint64_t numerator, std::uint64_t denominator) {
    if (denominator == 0U) {
        return {0U, 1U};
    }
    const auto divisor = std::gcd(numerator, denominator);
    return {numerator / divisor, denominator / divisor};
}

[[nodiscard]] std::string profile_name(std::uint8_t profile) {
    switch (profile) {
    case 66U: return "Baseline";
    case 77U: return "Main";
    case 88U: return "Extended";
    case 100U: return "High";
    case 110U: return "High 10";
    case 122U: return "High 4:2:2";
    case 244U: return "High 4:4:4 Predictive";
    case 44U: return "CAVLC 4:4:4 Intra";
    case 83U: return "Scalable Baseline";
    case 86U: return "Scalable High";
    case 118U: return "Multiview High";
    case 128U: return "Stereo High";
    default: return "Profile IDC " + std::to_string(profile);
    }
}

[[nodiscard]] std::string avc_level_name(std::uint8_t level) {
    if (level == 9U) return "1b";
    if (level >= 10U && level <= 62U) {
        const auto major = level / 10U;
        const auto minor = level % 10U;
        if (major >= 1U && major <= 6U && minor <= 2U) {
            return std::to_string(major) + "." + std::to_string(minor);
        }
    }
    return "Level IDC " + std::to_string(level);
}

[[nodiscard]] std::string hevc_level_name(std::uint8_t level) {
    switch (level) {
    case 30U: return "1.0";
    case 60U: return "2.0";
    case 63U: return "2.1";
    case 90U: return "3.0";
    case 93U: return "3.1";
    case 120U: return "4.0";
    case 123U: return "4.1";
    case 150U: return "5.0";
    case 153U: return "5.1";
    case 156U: return "5.2";
    case 180U: return "6.0";
    case 183U: return "6.1";
    case 186U: return "6.2";
    default: return "Level IDC " + std::to_string(level);
    }
}

[[nodiscard]] bool h264_level_exceeds_4_2(std::string_view level) noexcept {
    if (level.starts_with("Level IDC ")) {
        std::uint32_t idc{};
        for (const char character : level.substr(10U)) {
            if (character < '0' || character > '9') break;
            idc = idc * 10U + static_cast<std::uint32_t>(character - '0');
        }
        return idc > 42U;
    }
    if (level.size() >= 3U && level[0] >= '0' && level[0] <= '9' && level[1] == '.' &&
        level[2] >= '0' && level[2] <= '9') {
        const auto major = static_cast<unsigned int>(level[0] - '0');
        const auto minor = static_cast<unsigned int>(level[2] - '0');
        return major > 4U || (major == 4U && minor > 2U);
    }
    return false;
}

[[nodiscard]] std::string chroma_name(std::uint32_t chroma) {
    switch (chroma) {
    case 0U: return "4:0:0 monochrome";
    case 1U: return "4:2:0";
    case 2U: return "4:2:2";
    case 3U: return "4:4:4";
    default: return "Unknown chroma format";
    }
}

[[nodiscard]] std::string_view codec_name(std::string_view code, MediaStreamKind kind) noexcept {
    if (kind == MediaStreamKind::video) {
        if (code == "avc1" || code == "avc3" || code == "H264" || code == "h264") return "H.264 / AVC";
        if (code == "hvc1" || code == "hev1" || code == "HEVC" || code == "h265") return "H.265 / HEVC";
        if (code == "av01" || code == "AV01") return "AV1";
        if (code == "vp09" || code == "VP90") return "VP9";
        if (code == "vp08" || code == "VP80") return "VP8";
        if (code == "mp4v" || code == "XVID" || code == "DIVX") return "MPEG-4 Visual";
        if (code == "MJPG" || code == "mjpg") return "Motion JPEG";
        if (code == "FFV1") return "FFV1";
        if (code == "DIB " || code == "BI_RGB") return "Uncompressed RGB";
    } else if (kind == MediaStreamKind::audio) {
        if (code == "mp4a" || code == "AAC ") return "AAC / MPEG-4 Audio";
        if (code == "ac-3" || code == "AC-3") return "Dolby Digital (AC-3)";
        if (code == "ec-3") return "Dolby Digital Plus (E-AC-3)";
        if (code == "Opus" || code == "OPUS") return "Opus";
        if (code == "vorb" || code == "VORB") return "Vorbis";
        if (code == "alac") return "Apple Lossless (ALAC)";
        if (code == "fLaC" || code == "FLAC") return "FLAC";
        if (code == "lpcm" || code == "sowt" || code == "twos" || code == "PCM ") return "PCM";
        if (code == "mp3 " || code == ".mp3" || code == "MP3 ") return "MPEG Audio";
        if (code == "WMA2" || code == "WMA ") return "Windows Media Audio";
    } else if (kind == MediaStreamKind::subtitle) {
        if (code == "tx3g") return "3GPP Timed Text";
        if (code == "wvtt") return "WebVTT";
        if (code == "stpp") return "TTML";
        if (code == "c608") return "CEA-608 captions";
        if (code == "c708") return "CEA-708 captions";
    }
    return {};
}

[[nodiscard]] MediaStreamKind stream_kind_from_handler(std::string_view handler) noexcept {
    if (handler == "vide") return MediaStreamKind::video;
    if (handler == "soun") return MediaStreamKind::audio;
    if (handler == "subt" || handler == "text" || handler == "sbtl" || handler == "clcp") {
        return MediaStreamKind::subtitle;
    }
    if (handler == "meta" || handler == "hint") return MediaStreamKind::data;
    return MediaStreamKind::unknown;
}

[[nodiscard]] bool read_box(std::string_view bytes, std::size_t cursor, std::size_t parent_end,
                            Box& box) noexcept {
    if (cursor > parent_end || parent_end - cursor < 8U || parent_end > bytes.size()) {
        return false;
    }
    const std::uint32_t size32 = u32be(bytes, cursor);
    const auto type = bytes.substr(cursor + 4U, 4U);
    std::uint64_t size = size32;
    std::size_t header = 8U;
    if (size32 == 1U) {
        if (parent_end - cursor < 16U) return false;
        size = (static_cast<std::uint64_t>(u32be(bytes, cursor + 8U)) << 32U) |
               u32be(bytes, cursor + 12U);
        header = 16U;
    } else if (size32 == 0U) {
        size = parent_end - cursor;
    }
    if (size < header || size > parent_end - cursor) {
        return false;
    }
    const auto box_size = static_cast<std::size_t>(size);
    box = {type, cursor, cursor + header, cursor + box_size, header};
    return true;
}

[[nodiscard]] bool checked_add(std::uint64_t left, std::uint64_t right, std::uint64_t& result) noexcept {
    if (right > std::numeric_limits<std::uint64_t>::max() - left) return false;
    result = left + right;
    return true;
}

[[nodiscard]] bool checked_multiply(std::uint64_t left, std::uint64_t right,
                                    std::uint64_t& result) noexcept {
    if (left != 0U && right > std::numeric_limits<std::uint64_t>::max() / left) return false;
    result = left * right;
    return true;
}

class BitReader {
public:
    explicit BitReader(std::string_view bytes) : bytes_(bytes) {}

    [[nodiscard]] bool read_bits(unsigned int count, std::uint32_t& value) noexcept {
        if (count > 32U || count > remaining_bits()) return false;
        value = 0U;
        for (unsigned int index = 0U; index < count; ++index) {
            const auto byte = u8(bytes_, bit_offset_ / 8U);
            value = (value << 1U) | ((byte >> (7U - (bit_offset_ % 8U))) & 1U);
            ++bit_offset_;
        }
        return true;
    }

    [[nodiscard]] bool read_ue(std::uint32_t& value) noexcept {
        unsigned int zeros{};
        std::uint32_t bit{};
        while (true) {
            if (!read_bits(1U, bit)) return false;
            if (bit != 0U) break;
            if (++zeros > 31U) return false;
        }
        std::uint32_t suffix{};
        if (zeros != 0U && !read_bits(zeros, suffix)) return false;
        const std::uint64_t decoded = ((std::uint64_t{1U} << zeros) - 1ULL) + suffix;
        if (decoded > std::numeric_limits<std::uint32_t>::max()) return false;
        value = static_cast<std::uint32_t>(decoded);
        return true;
    }

    [[nodiscard]] bool read_se(std::int32_t& value) noexcept {
        std::uint32_t code{};
        if (!read_ue(code)) return false;
        const std::int64_t magnitude = (static_cast<std::int64_t>(code) + 1LL) / 2LL;
        const std::int64_t signed_value = (code & 1U) != 0U ? magnitude : -magnitude;
        if (signed_value < std::numeric_limits<std::int32_t>::min() ||
            signed_value > std::numeric_limits<std::int32_t>::max()) return false;
        value = static_cast<std::int32_t>(signed_value);
        return true;
    }

    [[nodiscard]] bool read_bit(bool& value) noexcept {
        std::uint32_t bit{};
        if (!read_bits(1U, bit)) return false;
        value = bit != 0U;
        return true;
    }

    [[nodiscard]] bool skip_bits(std::size_t count) noexcept {
        if (count > remaining_bits()) return false;
        bit_offset_ += count;
        return true;
    }

    [[nodiscard]] bool skip_scaling_list(std::size_t size) noexcept {
        std::int32_t last_scale = 8;
        std::int32_t next_scale = 8;
        for (std::size_t index = 0U; index < size; ++index) {
            if (next_scale != 0) {
                std::int32_t delta{};
                if (!read_se(delta)) return false;
                const auto wrapped = (static_cast<std::int64_t>(last_scale) + delta + 256LL) % 256LL;
                next_scale = static_cast<std::int32_t>(wrapped < 0 ? wrapped + 256LL : wrapped);
            }
            last_scale = next_scale == 0 ? last_scale : next_scale;
        }
        return true;
    }

private:
    [[nodiscard]] std::size_t remaining_bits() const noexcept {
        return bytes_.size() * 8U - bit_offset_;
    }

    std::string_view bytes_;
    std::size_t bit_offset_{};
};

[[nodiscard]] std::string rbsp_from_nal(std::string_view nal) {
    std::string rbsp;
    if (nal.size() < 2U || nal.size() > kMaxAvcSpsBytes) return rbsp;
    rbsp.reserve(nal.size() - 1U);
    unsigned int zero_count{};
    for (std::size_t index = 1U; index < nal.size(); ++index) {
        const auto byte = u8(nal, index);
        if (zero_count >= 2U && byte == 0x03U) {
            zero_count = 0U;
            continue;
        }
        rbsp.push_back(static_cast<char>(byte));
        zero_count = byte == 0U ? zero_count + 1U : 0U;
    }
    return rbsp;
}

void parse_avc_sps(std::string_view sps, MediaTrackReport& track) {
    const std::string rbsp = rbsp_from_nal(sps);
    if (rbsp.size() < 4U) return;
    BitReader reader(rbsp);
    std::uint32_t profile{};
    std::uint32_t constraint_level{};
    std::uint32_t level{};
    std::uint32_t ignored{};
    if (!reader.read_bits(8U, profile) || !reader.read_bits(8U, constraint_level) ||
        !reader.read_bits(8U, level) || !reader.read_ue(ignored)) {
        return;
    }
    (void)constraint_level;
    available(track.profile, "H.264 " + profile_name(static_cast<std::uint8_t>(profile)));
    available(track.level, avc_level_name(static_cast<std::uint8_t>(level)));

    const bool high_profile = profile == 100U || profile == 110U || profile == 122U || profile == 244U ||
                              profile == 44U || profile == 83U || profile == 86U || profile == 118U ||
                              profile == 128U || profile == 138U || profile == 139U || profile == 134U;
    std::uint32_t chroma = 1U;
    std::uint32_t bit_depth_luma_minus8{};
    if (high_profile) {
        if (!reader.read_ue(chroma) || chroma > 3U) return;
        if (chroma == 3U && !reader.skip_bits(1U)) return;
        if (!reader.read_ue(bit_depth_luma_minus8) || bit_depth_luma_minus8 > 8U) return;
        std::uint32_t bit_depth_chroma_minus8{};
        if (!reader.read_ue(bit_depth_chroma_minus8) || bit_depth_chroma_minus8 > 8U ||
            !reader.skip_bits(1U)) {
            return;
        }
        bool scaling_present{};
        if (!reader.read_bit(scaling_present)) return;
        if (scaling_present) {
            const std::size_t list_count = chroma == 3U ? 12U : 8U;
            for (std::size_t index = 0U; index < list_count; ++index) {
                bool list_present{};
                if (!reader.read_bit(list_present)) return;
                if (list_present && !reader.skip_scaling_list(index < 6U ? 16U : 64U)) return;
            }
        }
    }
    available(track.bit_depth, bit_depth_luma_minus8 + 8U);
    available(track.chroma_subsampling, chroma_name(chroma));
}

[[nodiscard]] std::string hex_fourcc(std::string_view code) {
    std::string result;
    result.reserve(4U);
    for (const char character : code) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte >= 0x20U && byte <= 0x7EU) result.push_back(character);
        else result.push_back('?');
    }
    return result;
}

void parse_avcc(std::string_view payload, MediaTrackReport& track) {
    if (payload.size() < 4U || u8(payload, 0U) != 1U) {
        unsupported(track.profile, "The AVC decoder configuration record is malformed or uses an unsupported version.");
        unsupported(track.level, "The AVC decoder configuration record is malformed or uses an unsupported version.");
        return;
    }
    const auto profile = u8(payload, 1U);
    const auto level = u8(payload, 3U);
    available(track.profile, "H.264 " + profile_name(profile));
    available(track.level, avc_level_name(level));
    if (payload.size() < 6U) return;
    const std::size_t sps_count = u8(payload, 5U) & 0x1FU;
    std::size_t cursor = 6U;
    for (std::size_t index = 0U; index < sps_count; ++index) {
        if (payload.size() - cursor < 2U) return;
        const auto length = static_cast<std::size_t>(u16be(payload, cursor));
        cursor += 2U;
        if (length == 0U || length > payload.size() - cursor) return;
        if (index == 0U) parse_avc_sps(payload.substr(cursor, length), track);
        cursor += length;
    }
}

void parse_hvcc(std::string_view payload, MediaTrackReport& track) {
    if (payload.size() < 19U || u8(payload, 0U) != 1U) {
        unsupported(track.profile, "The HEVC decoder configuration record is malformed or uses an unsupported version.");
        unsupported(track.level, "The HEVC decoder configuration record is malformed or uses an unsupported version.");
        return;
    }
    const auto profile_idc = u8(payload, 1U) & 0x1FU;
    const auto tier = (u8(payload, 1U) & 0x20U) != 0U ? "High tier" : "Main tier";
    const auto level = u8(payload, 12U);
    const auto chroma = u8(payload, 16U) & 0x03U;
    const auto bit_depth_luma = static_cast<std::uint32_t>((u8(payload, 17U) & 0x07U) + 8U);
    const auto bit_depth_chroma = static_cast<std::uint32_t>((u8(payload, 18U) & 0x07U) + 8U);
    std::string profile;
    switch (profile_idc) {
    case 1U: profile = "Main"; break;
    case 2U: profile = "Main 10"; break;
    case 3U: profile = "Main Still Picture"; break;
    case 4U: profile = "Range Extensions"; break;
    default: profile = "Profile IDC " + std::to_string(profile_idc); break;
    }
    available(track.profile, "H.265 " + profile + " (" + tier + ")");
    available(track.level, hevc_level_name(level));
    available(track.bit_depth, std::max(bit_depth_luma, bit_depth_chroma));
    available(track.chroma_subsampling, chroma_name(chroma));
}

void parse_av1c(std::string_view payload, MediaTrackReport& track) {
    if (payload.size() < 4U || (u8(payload, 0U) & 0x80U) == 0U || (u8(payload, 0U) & 0x7FU) != 1U) {
        unsupported(track.profile, "The AV1 codec configuration record is malformed or uses an unsupported version.");
        unsupported(track.level, "The AV1 codec configuration record is malformed or uses an unsupported version.");
        return;
    }
    const auto profile_idc = (u8(payload, 1U) >> 5U) & 0x07U;
    const auto level_idc = u8(payload, 1U) & 0x1FU;
    const auto high_bitdepth = (u8(payload, 2U) & 0x40U) != 0U;
    const auto twelve_bit = (u8(payload, 2U) & 0x20U) != 0U;
    const auto monochrome = (u8(payload, 2U) & 0x10U) != 0U;
    const auto subsampling_x = (u8(payload, 2U) & 0x08U) != 0U;
    const auto subsampling_y = (u8(payload, 2U) & 0x04U) != 0U;
    std::string profile;
    if (profile_idc == 0U) profile = "Main";
    else if (profile_idc == 1U) profile = "High";
    else if (profile_idc == 2U) profile = "Professional";
    else profile = "Profile " + std::to_string(profile_idc);
    available(track.profile, "AV1 " + profile);
    available(track.level, "Level " + std::to_string(level_idc) +
                           ((u8(payload, 2U) & 0x80U) != 0U ? " High tier" : " Main tier"));
    const std::uint32_t bit_depth = !high_bitdepth ? 8U : (twelve_bit ? 12U : 10U);
    available(track.bit_depth, bit_depth);
    if (monochrome) available(track.chroma_subsampling, "4:0:0 monochrome");
    else if (subsampling_x && subsampling_y) available(track.chroma_subsampling, "4:2:0");
    else if (subsampling_x && !subsampling_y) available(track.chroma_subsampling, "4:2:2");
    else if (!subsampling_x && !subsampling_y) available(track.chroma_subsampling, "4:4:4");
    else unavailable(track.chroma_subsampling, "AV1 chroma subsampling flags describe a nonstandard combination.");
}

[[nodiscard]] bool read_descriptor_length(std::string_view bytes, std::size_t& cursor,
                                          std::size_t end, std::size_t& length) noexcept {
    length = 0U;
    for (unsigned int index = 0U; index < 4U; ++index) {
        if (cursor >= end) return false;
        const auto value = u8(bytes, cursor++);
        if (length > (std::numeric_limits<std::size_t>::max() >> 7U)) return false;
        length = (length << 7U) | (value & 0x7FU);
        if ((value & 0x80U) == 0U) return true;
    }
    return false;
}

void parse_audio_specific_config(std::string_view config, MediaTrackReport& track) {
    if (config.size() < 2U) return;
    BitReader asc(config);
    std::uint32_t object{};
    if (!asc.read_bits(5U, object)) return;
    if (object == 31U) {
        std::uint32_t extended{};
        if (!asc.read_bits(6U, extended)) return;
        object = 32U + extended;
    }
    switch (object) {
    case 1U: available(track.profile, "AAC Main"); break;
    case 2U: available(track.profile, "AAC Low Complexity (LC)"); break;
    case 3U: available(track.profile, "AAC Scalable Sample Rate"); break;
    case 4U: available(track.profile, "AAC Long Term Prediction"); break;
    case 5U: available(track.profile, "HE-AAC (SBR)"); break;
    case 17U: available(track.profile, "AAC ER Low Complexity"); break;
    case 23U: available(track.profile, "AAC ER Low Delay"); break;
    case 29U: available(track.profile, "HE-AAC v2 (Parametric Stereo)"); break;
    default: available(track.profile, "MPEG-4 Audio Object Type " + std::to_string(object)); break;
    }
    std::uint32_t frequency_index{};
    if (!asc.read_bits(4U, frequency_index)) return;
    if (frequency_index == 15U) {
        std::uint32_t explicit_rate{};
        if (!asc.read_bits(24U, explicit_rate) || explicit_rate == 0U) return;
        available(track.sample_rate_hz, explicit_rate);
    }
    std::uint32_t channel_config{};
    if (!asc.read_bits(4U, channel_config)) return;
    static constexpr std::array<std::uint32_t, 16U> channel_counts{
        0U, 1U, 2U, 3U, 4U, 5U, 6U, 8U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U};
    if (channel_counts[channel_config] != 0U) {
        available(track.channel_count, channel_counts[channel_config]);
        available(track.audio_layout, audio_layout(channel_counts[channel_config]));
    } else {
        unavailable(track.audio_layout, "AAC channel configuration is program-defined and requires parsing a Program Config Element.");
    }
}

void parse_decoder_config(std::string_view decoder_config, MediaTrackReport& track) {
    if (decoder_config.size() < 13U) return;
    const auto object_type = u8(decoder_config, 0U);
    if (object_type != 0x40U && object_type != 0x66U && object_type != 0x67U && object_type != 0x68U) {
        available(track.codec, "MPEG-4 Audio object type " + std::to_string(object_type));
        return;
    }
    available(track.codec, "AAC / MPEG-4 Audio");
    std::size_t child = 13U;
    while (child < decoder_config.size()) {
        const auto tag = u8(decoder_config, child++);
        std::size_t length{};
        if (!read_descriptor_length(decoder_config, child, decoder_config.size(), length) ||
            length > decoder_config.size() - child) {
            break;
        }
        if (tag == 0x05U && length >= 2U) {
            parse_audio_specific_config(decoder_config.substr(child, length), track);
            return;
        }
        child += length;
    }
}

void parse_descriptor_list(std::string_view bytes, std::size_t begin, std::size_t end,
                           MediaTrackReport& track, unsigned int depth);

void parse_es_descriptor(std::string_view descriptor, MediaTrackReport& track, unsigned int depth) {
    if (descriptor.size() < 3U || depth > 2U) return;
    const auto flags = u8(descriptor, 2U);
    std::size_t cursor = 3U;
    if ((flags & 0x80U) != 0U) cursor += 2U;
    if ((flags & 0x40U) != 0U) {
        if (cursor >= descriptor.size()) return;
        const auto url_length = u8(descriptor, cursor++);
        cursor += url_length;
    }
    if ((flags & 0x20U) != 0U) cursor += 2U;
    if (cursor > descriptor.size()) return;
    parse_descriptor_list(descriptor, cursor, descriptor.size(), track, depth + 1U);
}

void parse_descriptor_list(std::string_view bytes, std::size_t begin, std::size_t end,
                           MediaTrackReport& track, unsigned int depth) {
    if (depth > 3U || begin > end || end > bytes.size()) return;
    std::size_t cursor = begin;
    while (cursor < end) {
        const auto tag = u8(bytes, cursor++);
        std::size_t length{};
        if (!read_descriptor_length(bytes, cursor, end, length) || length > end - cursor) return;
        const auto descriptor = bytes.substr(cursor, length);
        if (tag == 0x03U) parse_es_descriptor(descriptor, track, depth + 1U);
        else if (tag == 0x04U) parse_decoder_config(descriptor, track);
        cursor += length;
    }
}

void parse_esds(std::string_view payload, MediaTrackReport& track) {
    if (payload.size() < 5U || payload.size() > kMaxEsdsBytes) return;
    parse_descriptor_list(payload, 4U, payload.size(), track, 0U);
}

void parse_sample_entry(std::string_view bytes, const Box& sample_entry, Mp4TrackState& state,
                        std::size_t& boxes_examined, std::size_t box_limit,
                        std::stop_token cancellation, bool& malformed, bool& truncated) {
    auto& track = state.track;
    std::string_view code = sample_entry.type;
    if (track.kind == MediaStreamKind::unknown) {
        if (codec_name(code, MediaStreamKind::video).size() != 0U) track.kind = MediaStreamKind::video;
        else if (codec_name(code, MediaStreamKind::audio).size() != 0U) track.kind = MediaStreamKind::audio;
        else if (codec_name(code, MediaStreamKind::subtitle).size() != 0U) track.kind = MediaStreamKind::subtitle;
        initialize_track(track, track.index, track.kind);
    }
    const auto name = codec_name(code, track.kind);
    if (track.kind == MediaStreamKind::audio && code == "mp4a") {
        unavailable(track.codec, "The MP4 sample entry is generic MPEG-4 Audio; an ES descriptor is required to identify its object type.");
    } else if (!name.empty()) available(track.codec, std::string(name));
    else unsupported(track.codec, "The sample-entry codec identifier is not mapped to a supported codec label.");
    if (track.kind == MediaStreamKind::subtitle) {
        if (!name.empty()) available(track.subtitle_format, std::string(name));
        state.has_sample_entry = true;
        return;
    }
    if (track.kind != MediaStreamKind::video && track.kind != MediaStreamKind::audio) {
        state.has_sample_entry = true;
        return;
    }

    std::size_t child_start = sample_entry.payload;
    if (track.kind == MediaStreamKind::video) {
        if (sample_entry.end - sample_entry.payload < 78U) {
            malformed = true;
            return;
        }
        const auto width = u16be(bytes, sample_entry.payload + 24U);
        const auto height = u16be(bytes, sample_entry.payload + 26U);
        if (width > 0U) available(track.width, static_cast<std::uint32_t>(width));
        if (height > 0U) available(track.height, static_cast<std::uint32_t>(height));
        child_start = sample_entry.payload + 78U;
    } else if (track.kind == MediaStreamKind::audio) {
        if (sample_entry.end - sample_entry.payload < 28U) {
            malformed = true;
            return;
        }
        const auto version = u16be(bytes, sample_entry.payload + 8U);
        const auto channels = u16be(bytes, sample_entry.payload + 16U);
        const auto sample_bits = u16be(bytes, sample_entry.payload + 18U);
        const auto sample_rate_fixed = u32be(bytes, sample_entry.payload + 24U);
        const auto sample_rate = sample_rate_fixed >> 16U;
        if (channels > 0U) {
            available(track.channel_count, static_cast<std::uint32_t>(channels));
            available(track.audio_layout, audio_layout(channels));
        }
        if (sample_rate > 0U) available(track.sample_rate_hz, sample_rate);
        if (code == "lpcm" || code == "sowt" || code == "twos") {
            if (sample_bits > 0U) available(track.bit_depth, static_cast<std::uint32_t>(sample_bits));
            not_applicable(track.profile);
            not_applicable(track.level);
        }
        child_start += 28U + (version == 1U ? 16U : version == 2U ? 36U : 0U);
    }
    if (child_start > sample_entry.end) {
        malformed = true;
        return;
    }
    std::size_t cursor = child_start;
    while (cursor < sample_entry.end) {
        if (cancellation.stop_requested()) return;
        if (boxes_examined >= box_limit) {
            truncated = true;
            return;
        }
        Box config;
        if (!read_box(bytes, cursor, sample_entry.end, config)) {
            malformed = true;
            return;
        }
        ++boxes_examined;
        const auto payload = bytes.substr(config.payload, config.end - config.payload);
        if (config.type == "avcC" && track.kind == MediaStreamKind::video) parse_avcc(payload, track);
        else if (config.type == "hvcC" && track.kind == MediaStreamKind::video) parse_hvcc(payload, track);
        else if (config.type == "av1C" && track.kind == MediaStreamKind::video) parse_av1c(payload, track);
        else if (config.type == "esds" && track.kind == MediaStreamKind::audio) parse_esds(payload, track);
        cursor = config.end;
    }
    state.has_sample_entry = true;
}

void parse_stsd(std::string_view bytes, const Box& box, Mp4TrackState& state,
                std::size_t& boxes_examined, std::size_t box_limit, std::stop_token cancellation,
                bool& malformed, bool& truncated) {
    if (box.end - box.payload < 8U) {
        malformed = true;
        return;
    }
    const auto entry_count = u32be(bytes, box.payload + 4U);
    std::size_t cursor = box.payload + 8U;
    if (entry_count == 0U) {
        unavailable(state.track.codec, "The sample description contains no entries.");
        return;
    }
    if (boxes_examined >= box_limit) {
        truncated = true;
        return;
    }
    Box first_entry;
    if (!read_box(bytes, cursor, box.end, first_entry)) {
        malformed = true;
        return;
    }
    ++boxes_examined;
    parse_sample_entry(bytes, first_entry, state, boxes_examined, box_limit, cancellation,
                       malformed, truncated);
    if (entry_count > 1U) {
        state.track.codec.explanation = "The first sample description was inspected; additional descriptions may switch codec or profile.";
        state.track.profile.explanation = "The first sample description was inspected; additional descriptions may differ.";
        state.track.level.explanation = "The first sample description was inspected; additional descriptions may differ.";
        truncated = true;
    }
}

void parse_mp4_track_box(std::string_view bytes, const Box& box, Mp4TrackState& state,
                         std::size_t& boxes_examined, const MediaCompatibilityOptions& options,
                         std::stop_token cancellation, bool& malformed, bool& truncated,
                         std::size_t depth);

void parse_mp4_range(std::string_view bytes, std::size_t begin, std::size_t end,
                     Mp4TrackState* state, std::size_t& boxes_examined,
                     const MediaCompatibilityOptions& options, std::stop_token cancellation,
                     bool& malformed, bool& truncated, std::size_t depth) {
    if (depth > options.maximum_container_depth) {
        truncated = true;
        return;
    }
    std::size_t cursor = begin;
    while (cursor < end) {
        if (cancellation.stop_requested()) return;
        if (boxes_examined >= options.maximum_boxes_or_chunks) {
            truncated = true;
            return;
        }
        Box box;
        if (!read_box(bytes, cursor, end, box)) {
            malformed = true;
            return;
        }
        ++boxes_examined;
        if (state != nullptr) {
            if (box.type == "hdlr") {
                if (box.end - box.payload >= 12U) {
                    const auto handler = bytes.substr(box.payload + 8U, 4U);
                    const auto kind = stream_kind_from_handler(handler);
                    if (kind != MediaStreamKind::unknown) {
                        const auto index = state->track.index;
                        initialize_track(state->track, index, kind);
                    }
                } else {
                    malformed = true;
                }
            } else if (box.type == "mdhd") {
                if (box.end - box.payload < 20U) {
                    malformed = true;
                } else {
                    const auto version = u8(bytes, box.payload);
                    const auto offset = version == 1U ? 20U : 12U;
                    const auto need = version == 1U ? 32U : 20U;
                    if (box.end - box.payload < need) malformed = true;
                    else state->media_timescale = u32be(bytes, box.payload + offset);
                }
            } else if (box.type == "stts") {
                if (box.end - box.payload < 8U) {
                    malformed = true;
                } else {
                    const auto entries = u32be(bytes, box.payload + 4U);
                    std::size_t entry = box.payload + 8U;
                    std::uint64_t count_sum{};
                    std::uint64_t duration_sum{};
                    bool timing_usable = true;
                    if (entries > kMaximumTimingEntries) {
                        truncated = true;
                        unavailable(state->track.frame_rate, "The sample timing table exceeds the 100000-entry analysis limit.");
                        cursor = box.end;
                        continue;
                    }
                    for (std::uint32_t index = 0U; index < entries; ++index) {
                        if (box.end - entry < 8U) { malformed = true; break; }
                        std::uint64_t next_count{};
                        std::uint64_t duration{};
                        const auto sample_count = u32be(bytes, entry);
                        const auto delta = u32be(bytes, entry + 4U);
                        if (!checked_add(count_sum, sample_count, next_count) ||
                            !checked_multiply(sample_count, delta, duration) ||
                            !checked_add(duration_sum, duration, duration_sum)) {
                            unavailable(state->track.frame_rate, "Sample timing totals exceed the safe integer range.");
                            timing_usable = false;
                            break;
                        }
                        count_sum = next_count;
                        entry += 8U;
                    }
                    if (!malformed && timing_usable && count_sum > 0U && duration_sum > 0U) {
                        state->sample_count = count_sum;
                        state->sample_duration_ticks = duration_sum;
                        state->have_stts = true;
                    }
                }
            } else if (box.type == "stsd") {
                parse_stsd(bytes, box, *state, boxes_examined, options.maximum_boxes_or_chunks,
                           cancellation, malformed, truncated);
            }
        }
        if (box.type == "mdia" || box.type == "minf" || box.type == "stbl" ||
                   box.type == "edts" || box.type == "dinf" || box.type == "mvex" ||
                   box.type == "meta" || box.type == "moof" || box.type == "traf") {
            std::size_t child_begin = box.payload;
            if (box.type == "meta") {
                if (box.end - child_begin < 4U) { malformed = true; return; }
                child_begin += 4U;
            }
            parse_mp4_range(bytes, child_begin, box.end, state, boxes_examined, options,
                            cancellation, malformed, truncated, depth + 1U);
        }
        cursor = box.end;
    }
}

void parse_mp4_track_box(std::string_view bytes, const Box& box, Mp4TrackState& state,
                         std::size_t& boxes_examined, const MediaCompatibilityOptions& options,
                         std::stop_token cancellation, bool& malformed, bool& truncated,
                         std::size_t depth) {
    parse_mp4_range(bytes, box.payload, box.end, &state, boxes_examined, options,
                    cancellation, malformed, truncated, depth + 1U);
    if (state.track.kind == MediaStreamKind::video && state.media_timescale > 0U && state.have_stts &&
        state.sample_duration_ticks > 0U) {
        std::uint64_t numerator{};
        if (checked_multiply(state.sample_count, state.media_timescale, numerator)) {
            available(state.track.frame_rate, reduce_rational(numerator, state.sample_duration_ticks),
                      "Average rate derived from the sample timing table; variable frame timestamps are not expanded.");
        } else {
            unavailable(state.track.frame_rate, "The derived frame-rate numerator exceeds the safe integer range.");
        }
    }
}

void parse_mp4_movie(std::string_view bytes, const Box& moov, MediaCompatibilityReport& report,
                     const MediaCompatibilityOptions& options, std::stop_token cancellation,
                     bool& malformed) {
    std::size_t cursor = moov.payload;
    while (cursor < moov.end) {
        if (cancellation.stop_requested()) return;
        if (report.boxes_or_chunks_examined >= options.maximum_boxes_or_chunks) {
            report.structure_scan_truncated = true;
            return;
        }
        Box box;
        if (!read_box(bytes, cursor, moov.end, box)) {
            malformed = true;
            return;
        }
        ++report.boxes_or_chunks_examined;
        if (box.type == "trak") {
            if (report.tracks.size() >= options.maximum_tracks) {
                report.track_scan_truncated = true;
            } else {
                Mp4TrackState state;
                initialize_track(state.track, report.tracks.size() + 1U, MediaStreamKind::unknown);
                bool truncated = false;
                parse_mp4_track_box(bytes, box, state, report.boxes_or_chunks_examined, options,
                                    cancellation, malformed, truncated, 1U);
                report.structure_scan_truncated = report.structure_scan_truncated || truncated;
                if (state.track.kind != MediaStreamKind::unknown || state.has_sample_entry) {
                    if (state.track.kind == MediaStreamKind::unknown) state.track.kind = MediaStreamKind::data;
                    report.tracks.push_back(std::move(state.track));
                }
            }
        }
        cursor = box.end;
    }
}

[[nodiscard]] OperationResult<bool> inspect_mp4(std::string_view bytes, MediaCompatibilityReport& report,
                                                const MediaCompatibilityOptions& options,
                                                std::stop_token cancellation) {
    Box ftyp;
    if (!read_box(bytes, 0U, bytes.size(), ftyp) || ftyp.type != "ftyp" || ftyp.end - ftyp.payload < 8U) {
        return invalid("ISO Base Media file has an invalid or truncated ftyp box.");
    }
    const auto major_brand = bytes.substr(ftyp.payload, 4U);
    report.container_kind = MediaContainerKind::iso_base_media;
    if (major_brand == "qt  ") available(report.container, std::string("QuickTime / ISO Base Media"));
    else available(report.container, std::string("MP4 / ISO Base Media (brand ") + hex_fourcc(major_brand) + ")");
    available(report.stream_inventory, true, "Track metadata is read from movie and sample-description boxes; media packets are not decoded.");

    std::size_t cursor = ftyp.end;
    bool found_movie = false;
    bool malformed = false;
    while (cursor < bytes.size()) {
        if (cancellation.stop_requested()) return cancelled();
        if (report.boxes_or_chunks_examined >= options.maximum_boxes_or_chunks) {
            report.structure_scan_truncated = true;
            break;
        }
        Box box;
        if (!read_box(bytes, cursor, bytes.size(), box)) {
            return invalid("ISO Base Media top-level box is truncated or has an invalid size.");
        }
        ++report.boxes_or_chunks_examined;
        if (box.type == "moov") {
            found_movie = true;
            parse_mp4_movie(bytes, box, report, options, cancellation, malformed);
            if (malformed) return invalid("ISO Base Media track metadata contains a malformed box.");
        }
        cursor = box.end;
    }
    if (!found_movie) {
        unavailable(report.stream_inventory, "No movie metadata box was found; fragmented or incomplete files need an external probe.");
        report.recommendation = {MediaCorrectionKind::external_probe_required, "MP4", {}, false,
                                 "No complete stream inventory could be read, so no container or codec change is recommended."};
    }
    return true;
}

[[nodiscard]] std::string avi_audio_codec(std::uint16_t tag, std::uint16_t bits) {
    switch (tag) {
    case 0x0001U: return "PCM";
    case 0x0003U: return "IEEE Float";
    case 0x0050U: return "MPEG Audio";
    case 0x0055U: return "MP3";
    case 0x2000U: return "Dolby Digital (AC-3)";
    case 0x2001U: return "DTS";
    case 0x00FFU: return "AAC";
    case 0x0161U: return "Windows Media Audio 9";
    default: return "WAVE format tag 0x" + std::to_string(tag) + " (" + std::to_string(bits) + "-bit field)";
    }
}

[[nodiscard]] bool next_riff_chunk(std::string_view bytes, std::size_t cursor, std::size_t end,
                                   std::string_view& id, std::size_t& payload,
                                   std::size_t& chunk_end) noexcept {
    if (cursor > end || end - cursor < 8U || end > bytes.size()) return false;
    id = bytes.substr(cursor, 4U);
    const std::uint64_t length = u32le(bytes, cursor + 4U);
    const std::uint64_t payload_start = static_cast<std::uint64_t>(cursor) + 8ULL;
    const std::uint64_t payload_end = payload_start + length;
    const std::uint64_t next = payload_end + (length & 1ULL);
    if (next > end) return false;
    payload = static_cast<std::size_t>(payload_start);
    chunk_end = static_cast<std::size_t>(next);
    return true;
}

[[nodiscard]] OperationResult<bool> parse_avi_stream(std::string_view bytes, std::size_t begin,
                                                     std::size_t end, std::size_t index,
                                                     MediaTrackReport& track,
                                                     std::uint32_t& rate, std::uint32_t& scale,
                                                     std::size_t& examined, std::size_t max_chunks,
                                                     std::stop_token cancellation) {
    std::string_view stream_type;
    std::string_view handler;
    std::string_view format_data;
    std::size_t cursor = begin;
    bool saw_header = false;
    while (cursor < end) {
        if (cancellation.stop_requested()) return cancelled();
        if (examined >= max_chunks) return true;
        std::string_view id;
        std::size_t payload{};
        std::size_t next{};
        if (!next_riff_chunk(bytes, cursor, end, id, payload, next)) {
            return invalid("AVI stream list contains a malformed chunk.");
        }
        ++examined;
        const auto length = static_cast<std::size_t>(u32le(bytes, cursor + 4U));
        if (id == "strh") {
            if (length < 56U) return invalid("AVI stream header is shorter than 56 bytes.");
            stream_type = bytes.substr(payload, 4U);
            handler = bytes.substr(payload + 4U, 4U);
            scale = u32le(bytes, payload + 20U);
            rate = u32le(bytes, payload + 24U);
            saw_header = true;
        } else if (id == "strf") {
            format_data = bytes.substr(payload, length);
        }
        cursor = next;
    }
    if (!saw_header) return true;

    MediaStreamKind kind = MediaStreamKind::unknown;
    if (stream_type == "vids") kind = MediaStreamKind::video;
    else if (stream_type == "auds") kind = MediaStreamKind::audio;
    else if (stream_type == "txts" || stream_type == "sbtl") kind = MediaStreamKind::subtitle;
    else kind = MediaStreamKind::data;
    initialize_track(track, index, kind);

    if (kind == MediaStreamKind::video) {
        if (rate > 0U && scale > 0U) {
            available(track.frame_rate, reduce_rational(rate, scale), "Nominal AVI stream rate divided by stream scale.");
        }
        if (format_data.size() >= 20U) {
            const auto header_size = u32le(format_data, 0U);
            const auto width = u32le(format_data, 4U);
            const auto raw_height = std::bit_cast<std::int32_t>(u32le(format_data, 8U));
            const auto bit_count = u16le(format_data, 14U);
            auto compression = format_data.substr(16U, 4U);
            if (width > 0U) available(track.width, width);
            if (raw_height != 0) {
                const auto absolute_height = raw_height < 0 ? -static_cast<std::int64_t>(raw_height)
                                                            : static_cast<std::int64_t>(raw_height);
                available(track.height, static_cast<std::uint32_t>(absolute_height));
            }
            if ((compression == std::string_view("\0\0\0\0", 4U) || compression == "RGB ") && bit_count > 0U) {
                available(track.codec, "Uncompressed RGB");
                available(track.bit_depth, static_cast<std::uint32_t>(bit_count));
                unavailable(track.chroma_subsampling, "Uncompressed RGB does not use Y'CbCr chroma subsampling.");
            } else {
                if (compression == std::string_view("\0\0\0\0", 4U)) compression = handler;
                const auto label = codec_name(compression, MediaStreamKind::video);
                if (!label.empty()) available(track.codec, std::string(label));
                else unsupported(track.codec, "AVI video codec FourCC " + hex_fourcc(compression) + " is not mapped.");
                unavailable(track.bit_depth, "AVI bitmap bit count describes the decompressed output format, not necessarily the encoded video bit depth.");
                unavailable(track.chroma_subsampling, "AVI stream headers do not reliably describe encoded chroma subsampling.");
            }
            if (header_size < 20U) return invalid("AVI bitmap format header declares an invalid size.");
        } else {
            unsupported(track.codec, "AVI video stream format data is absent or too short to identify its codec.");
        }
    } else if (kind == MediaStreamKind::audio) {
        if (format_data.size() < 16U) {
            unsupported(track.codec, "AVI audio stream format data is absent or too short to identify its codec.");
        } else {
            const auto tag = u16le(format_data, 0U);
            const auto channels = u16le(format_data, 2U);
            const auto rate_hz = u32le(format_data, 4U);
            const auto bit_count = u16le(format_data, 14U);
            if (tag == 0x0001U || tag == 0x0003U || tag == 0x0050U || tag == 0x0055U ||
                tag == 0x2000U || tag == 0x2001U || tag == 0x00FFU || tag == 0x0161U) {
                available(track.codec, avi_audio_codec(tag, bit_count));
            } else {
                unsupported(track.codec, "AVI audio format tag " + std::to_string(tag) + " is not mapped.");
            }
            if (channels > 0U) {
                available(track.channel_count, static_cast<std::uint32_t>(channels));
                available(track.audio_layout, audio_layout(channels));
            }
            if (rate_hz > 0U) available(track.sample_rate_hz, rate_hz);
            if ((tag == 0x0001U || tag == 0x0003U) && bit_count > 0U) {
                available(track.bit_depth, static_cast<std::uint32_t>(bit_count));
                not_applicable(track.profile);
                not_applicable(track.level);
            }
        }
    } else if (kind == MediaStreamKind::subtitle) {
        const auto label = codec_name(handler, kind);
        if (!label.empty()) {
            available(track.subtitle_format, std::string(label));
            available(track.codec, "AVI text stream " + hex_fourcc(handler));
        } else {
            unsupported(track.subtitle_format, "AVI text stream codec is not recognized.");
            unsupported(track.codec, "AVI text stream codec is not recognized.");
        }
    }
    return true;
}

[[nodiscard]] OperationResult<bool> parse_avi(std::string_view bytes, MediaCompatibilityReport& report,
                                              const MediaCompatibilityOptions& options,
                                              std::stop_token cancellation) {
    if (bytes.size() < 12U || !fourcc(bytes, 0U, "RIFF") || !fourcc(bytes, 8U, "AVI ")) {
        return invalid("AVI RIFF header is malformed.");
    }
    const std::uint64_t riff_end64 = static_cast<std::uint64_t>(u32le(bytes, 4U)) + 8ULL;
    if (riff_end64 < 12U || riff_end64 > bytes.size()) return invalid("AVI RIFF size exceeds the supplied input.");
    const auto riff_end = static_cast<std::size_t>(riff_end64);
    available(report.container, std::string("AVI (RIFF)"));
    report.container_kind = MediaContainerKind::avi;
    available(report.stream_inventory, true, "AVI stream headers and format blocks were inspected; encoded frames were not decoded.");

    std::size_t cursor = 12U;
    while (cursor < riff_end) {
        if (cancellation.stop_requested()) return cancelled();
        if (report.boxes_or_chunks_examined >= options.maximum_boxes_or_chunks) {
            report.structure_scan_truncated = true;
            break;
        }
        std::string_view id;
        std::size_t payload{};
        std::size_t next{};
        if (!next_riff_chunk(bytes, cursor, riff_end, id, payload, next)) {
            return invalid("AVI RIFF contains a malformed top-level chunk.");
        }
        ++report.boxes_or_chunks_examined;
        const auto payload_end = next - ((u32le(bytes, cursor + 4U) & 1U) != 0U ? 1U : 0U);
        if (id == "LIST" && payload_end - payload >= 4U && bytes.substr(payload, 4U) == "hdrl") {
            std::size_t sub = payload + 4U;
            while (sub < payload_end) {
                if (report.boxes_or_chunks_examined >= options.maximum_boxes_or_chunks) {
                    report.structure_scan_truncated = true;
                    break;
                }
                std::string_view sub_id;
                std::size_t sub_payload{};
                std::size_t sub_next{};
                if (!next_riff_chunk(bytes, sub, payload_end, sub_id, sub_payload, sub_next)) {
                    return invalid("AVI header list contains a malformed chunk.");
                }
                ++report.boxes_or_chunks_examined;
                const auto sub_end = sub_next - ((u32le(bytes, sub + 4U) & 1U) != 0U ? 1U : 0U);
                if (sub_id == "LIST" && sub_end - sub_payload >= 4U && bytes.substr(sub_payload, 4U) == "strl") {
                    if (report.tracks.size() >= options.maximum_tracks) {
                        report.track_scan_truncated = true;
                    } else {
                        MediaTrackReport track;
                        std::uint32_t rate{};
                        std::uint32_t scale{};
                        auto result = parse_avi_stream(bytes, sub_payload + 4U, sub_end,
                                                       report.tracks.size() + 1U, track, rate, scale,
                                                       report.boxes_or_chunks_examined,
                                                       options.maximum_boxes_or_chunks, cancellation);
                        if (std::holds_alternative<OperationError>(result)) return std::get<OperationError>(result);
                        if (report.boxes_or_chunks_examined >= options.maximum_boxes_or_chunks) {
                            report.structure_scan_truncated = true;
                        }
                        if (track.kind != MediaStreamKind::unknown) report.tracks.push_back(std::move(track));
                    }
                }
                sub = sub_next;
            }
        }
        cursor = next;
    }
    return true;
}

[[nodiscard]] OperationResult<bool> parse_wave(std::string_view bytes, MediaCompatibilityReport& report,
                                               const MediaCompatibilityOptions& options,
                                               std::stop_token cancellation) {
    if (bytes.size() < 12U || !fourcc(bytes, 0U, "RIFF") || !fourcc(bytes, 8U, "WAVE")) {
        return invalid("WAVE RIFF header is malformed.");
    }
    const std::uint64_t riff_end64 = static_cast<std::uint64_t>(u32le(bytes, 4U)) + 8ULL;
    if (riff_end64 < 12U || riff_end64 > bytes.size()) return invalid("WAVE RIFF size exceeds the supplied input.");
    const auto riff_end = static_cast<std::size_t>(riff_end64);
    available(report.container, std::string("WAVE (RIFF)"));
    report.container_kind = MediaContainerKind::wave;
    available(report.stream_inventory, true, "The WAVE format chunk was inspected; sample data was not decoded.");

    std::uint16_t format_tag{};
    std::uint16_t channels{};
    std::uint16_t bits{};
    std::uint32_t rate{};
    std::uint32_t channel_mask{};
    bool have_format = false;
    std::size_t cursor = 12U;
    while (cursor < riff_end) {
        if (cancellation.stop_requested()) return cancelled();
        if (report.boxes_or_chunks_examined >= options.maximum_boxes_or_chunks) {
            report.structure_scan_truncated = true;
            break;
        }
        std::string_view id;
        std::size_t payload{};
        std::size_t next{};
        if (!next_riff_chunk(bytes, cursor, riff_end, id, payload, next)) {
            return invalid("WAVE contains a malformed RIFF chunk.");
        }
        ++report.boxes_or_chunks_examined;
        const auto data_size = next - payload - ((u32le(bytes, cursor + 4U) & 1U) != 0U ? 1U : 0U);
        if (id == "fmt ") {
            if (have_format) return invalid("WAVE contains more than one format chunk.");
            if (data_size < 16U) return invalid("WAVE format chunk is shorter than 16 bytes.");
            format_tag = u16le(bytes, payload);
            channels = u16le(bytes, payload + 2U);
            rate = u32le(bytes, payload + 4U);
            bits = u16le(bytes, payload + 14U);
            if (format_tag == 0xFFFEU) {
                if (data_size < 40U) return invalid("WAVE extensible format chunk is truncated.");
                channel_mask = u32le(bytes, payload + 20U);
                const auto subformat_tag = u32le(bytes, payload + 24U);
                static constexpr std::array<std::uint8_t, 8U> subformat_tail{
                    0x80U, 0x00U, 0x00U, 0xAAU, 0x00U, 0x38U, 0x9BU, 0x71U};
                bool standard_subformat = (subformat_tag == 1U || subformat_tag == 3U) &&
                                          u16le(bytes, payload + 28U) == 0U &&
                                          u16le(bytes, payload + 30U) == 0x0010U;
                for (std::size_t byte = 0U; standard_subformat && byte < subformat_tail.size(); ++byte) {
                    standard_subformat = u8(bytes, payload + 32U + byte) == subformat_tail[byte];
                }
                format_tag = standard_subformat ? static_cast<std::uint16_t>(subformat_tag) : 0xFFFFU;
                const auto valid_bits = u16le(bytes, payload + 18U);
                if (valid_bits != 0U) {
                    if (valid_bits > bits) return invalid("WAVE extensible valid bit depth exceeds the sample container depth.");
                    bits = valid_bits;
                }
            }
            have_format = true;
        }
        cursor = next;
    }
    if (!have_format && report.structure_scan_truncated) {
        unavailable(report.stream_inventory, "The configured chunk limit was reached before the WAVE format chunk was found.");
        return true;
    }
    if (!have_format || channels == 0U || rate == 0U) {
        return invalid("WAVE format chunk is missing or has invalid channel and sample-rate values.");
    }
    MediaTrackReport track;
    initialize_track(track, 1U, MediaStreamKind::audio);
    if (format_tag == 0x0001U) {
        available(track.codec, "PCM");
        not_applicable(track.profile);
        not_applicable(track.level);
    } else if (format_tag == 0x0003U) {
        available(track.codec, "IEEE Float");
        not_applicable(track.profile);
        not_applicable(track.level);
    }
    else if (format_tag == 0x0055U) available(track.codec, "MP3");
    else if (format_tag == 0x00FFU) available(track.codec, "AAC");
    else if (format_tag == 0x2000U) available(track.codec, "Dolby Digital (AC-3)");
    else unsupported(track.codec, "WAVE format tag " + std::to_string(format_tag) + " is not mapped to a recognized codec.");
    available(track.channel_count, static_cast<std::uint32_t>(channels));
    available(track.audio_layout, audio_layout(channels));
    if (channel_mask != 0U) {
        static constexpr std::array<std::pair<std::uint32_t, std::string_view>, 12U> masks{{
            {0x00000001U, "front left"}, {0x00000002U, "front right"}, {0x00000004U, "front center"},
            {0x00000008U, "LFE"}, {0x00000010U, "back left"}, {0x00000020U, "back right"},
            {0x00000100U, "back center"}, {0x00000200U, "side left"}, {0x00000400U, "side right"},
            {0x00000800U, "top center"}, {0x00001000U, "top front left"}, {0x00002000U, "top front right"}}};
        std::string layout;
        std::uint32_t mapped_mask{};
        for (const auto& [mask, name] : masks) {
            if ((channel_mask & mask) != 0U) {
                if (!layout.empty()) layout += ", ";
                layout += name;
                mapped_mask |= mask;
            }
        }
        if (!layout.empty() && mapped_mask == channel_mask) {
            available(track.audio_layout, std::move(layout), "Speaker labels use the WAVE extensible channel mask.");
        } else {
            unavailable(track.audio_layout, "The WAVE extensible channel mask contains speaker positions not labeled by this inspector.");
        }
    }
    available(track.sample_rate_hz, rate);
    if ((format_tag == 0x0001U || format_tag == 0x0003U) && bits > 0U) {
        available(track.bit_depth, static_cast<std::uint32_t>(bits));
    }
    report.tracks.push_back(std::move(track));
    return true;
}

[[nodiscard]] bool is_matroska(std::string_view bytes) noexcept {
    return bytes.size() >= 4U && u8(bytes, 0U) == 0x1AU && u8(bytes, 1U) == 0x45U &&
           u8(bytes, 2U) == 0xDFU && u8(bytes, 3U) == 0xA3U;
}

[[nodiscard]] std::string_view ebml_document_type(std::string_view bytes) noexcept {
    if (!is_matroska(bytes) || bytes.size() < 5U) return {};
    const auto read_vint_length = [](std::uint8_t first) noexcept {
        for (unsigned int length = 1U; length <= 8U; ++length) {
            if ((first & (0x80U >> (length - 1U))) != 0U) return length;
        }
        return 0U;
    };
    const auto header_length = read_vint_length(u8(bytes, 4U));
    if (header_length == 0U || header_length > 8U || bytes.size() - 4U < header_length) return {};
    std::uint64_t header_size{};
    const auto marker = static_cast<std::uint8_t>(0x80U >> (header_length - 1U));
    header_size = u8(bytes, 4U) & static_cast<std::uint8_t>(marker - 1U);
    for (unsigned int index = 1U; index < header_length; ++index) {
        header_size = (header_size << 8U) | u8(bytes, 4U + index);
    }
    const std::uint64_t header_end64 = 4ULL + header_length + header_size;
    if (header_end64 > bytes.size()) return {};
    const auto header_end = static_cast<std::size_t>(header_end64);
    std::size_t cursor = 4U + header_length;
    while (cursor < header_end) {
        const auto id_length = read_vint_length(u8(bytes, cursor));
        if (id_length == 0U || id_length > 4U || header_end - cursor < id_length + 1U) return {};
        std::uint32_t id{};
        for (unsigned int index = 0U; index < id_length; ++index) id = (id << 8U) | u8(bytes, cursor + index);
        cursor += id_length;
        const auto size_length = read_vint_length(u8(bytes, cursor));
        if (size_length == 0U || size_length > 8U || header_end - cursor < size_length) return {};
        std::uint64_t size = u8(bytes, cursor) & static_cast<std::uint8_t>((0x80U >> (size_length - 1U)) - 1U);
        for (unsigned int index = 1U; index < size_length; ++index) size = (size << 8U) | u8(bytes, cursor + index);
        cursor += size_length;
        if (size > header_end - cursor) return {};
        if (id == 0x4282U) return bytes.substr(cursor, static_cast<std::size_t>(size));
        cursor += static_cast<std::size_t>(size);
    }
    return {};
}

[[nodiscard]] bool is_mpeg_ts(std::string_view bytes) noexcept {
    constexpr std::size_t packet_size = 188U;
    return bytes.size() >= packet_size * 2U + 1U &&
           u8(bytes, 0U) == 0x47U && u8(bytes, packet_size) == 0x47U &&
           u8(bytes, packet_size * 2U) == 0x47U;
}

constexpr std::size_t kMpegTransportPacketBytes = 188U;
constexpr std::size_t kMaximumMpegPrograms = 1'024U;
constexpr std::size_t kMaximumMpegPsiSectionBytes = 1'024U;

struct MpegPsiAssembler {
    std::vector<std::uint8_t> pending;
    std::size_t expected_bytes{};
};

struct MpegProgram {
    std::uint16_t number{};
    std::uint16_t pid{};
    std::uint8_t version{};
    bool version_known{};
    std::array<bool, 256U> sections{};
    std::uint8_t last_section{};
};

[[nodiscard]] std::uint32_t mpeg_section_crc(std::span<const std::uint8_t> bytes) noexcept {
    std::uint32_t crc = 0xFFFF'FFFFU;
    for (const auto byte : bytes) {
        crc ^= static_cast<std::uint32_t>(byte) << 24U;
        for (unsigned int bit = 0U; bit < 8U; ++bit) {
            crc = (crc & 0x8000'0000U) != 0U ? (crc << 1U) ^ 0x04C1'1DB7U : crc << 1U;
        }
    }
    return crc;
}

[[nodiscard]] bool append_psi_bytes(MpegPsiAssembler& assembler, std::span<const std::uint8_t> bytes,
                                    bool may_start_sections,
                                    std::vector<std::vector<std::uint8_t>>& completed) {
    std::size_t cursor{};
    while (cursor < bytes.size()) {
        if (assembler.pending.empty()) {
            if (!may_start_sections || bytes[cursor] == 0xFFU) return true;
            assembler.expected_bytes = 0U;
        }
        if (assembler.pending.size() < 3U) {
            const auto count = std::min(3U - assembler.pending.size(), bytes.size() - cursor);
            assembler.pending.insert(assembler.pending.end(), bytes.begin() + static_cast<std::ptrdiff_t>(cursor),
                                     bytes.begin() + static_cast<std::ptrdiff_t>(cursor + count));
            cursor += count;
            if (assembler.pending.size() < 3U) return true;
            const auto section_length = static_cast<std::size_t>(
                ((assembler.pending[1U] & 0x0FU) << 8U) | assembler.pending[2U]);
            if (section_length < 4U || section_length > kMaximumMpegPsiSectionBytes - 3U) return false;
            assembler.expected_bytes = section_length + 3U;
        }
        const auto remaining = assembler.expected_bytes - assembler.pending.size();
        const auto count = std::min(remaining, bytes.size() - cursor);
        assembler.pending.insert(assembler.pending.end(), bytes.begin() + static_cast<std::ptrdiff_t>(cursor),
                                 bytes.begin() + static_cast<std::ptrdiff_t>(cursor + count));
        cursor += count;
        if (assembler.pending.size() == assembler.expected_bytes) {
            completed.push_back(std::move(assembler.pending));
            assembler.pending.clear();
            assembler.expected_bytes = 0U;
            if (!may_start_sections) return true;
        }
    }
    return true;
}

[[nodiscard]] bool feed_psi_packet(MpegPsiAssembler& assembler, std::string_view bytes,
                                   std::size_t packet_offset, std::size_t payload_offset,
                                   bool payload_unit_start,
                                   std::vector<std::vector<std::uint8_t>>& completed) {
    if (payload_offset >= kMpegTransportPacketBytes) return true;
    const auto payload = bytes.substr(packet_offset + payload_offset,
                                     kMpegTransportPacketBytes - payload_offset);
    const auto payload_bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
    if (!payload_unit_start) return append_psi_bytes(assembler, payload_bytes, false, completed);
    if (payload.empty()) return false;
    const auto pointer_bytes = static_cast<std::size_t>(payload_bytes.front());
    if (pointer_bytes > payload_bytes.size() - 1U) return false;
    if (pointer_bytes != 0U &&
        !append_psi_bytes(assembler, payload_bytes.subspan(1U, pointer_bytes), false, completed)) return false;
    if (!assembler.pending.empty()) return false;
    return append_psi_bytes(assembler, payload_bytes.subspan(1U + pointer_bytes), true, completed);
}

[[nodiscard]] bool valid_psi_section(std::span<const std::uint8_t> section,
                                     std::uint8_t table_id, std::size_t minimum_size) noexcept {
    if (section.size() < minimum_size || section[0U] != table_id ||
        (section[1U] & 0x80U) == 0U ||
        section.size() != 3U + static_cast<std::size_t>(((section[1U] & 0x0FU) << 8U) | section[2U]))
        return false;
    return mpeg_section_crc(section) == 0U;
}

[[nodiscard]] std::uint16_t transport_pid(std::uint8_t high, std::uint8_t low) noexcept {
    return static_cast<std::uint16_t>(((high & 0x1FU) << 8U) | low);
}

[[nodiscard]] bool parse_pat_section(std::span<const std::uint8_t> section,
                                     std::vector<MpegProgram>& programs,
                                     std::array<bool, 256U>& pat_sections,
                                     std::optional<std::uint8_t>& pat_last_section,
                                     std::optional<std::uint8_t>& pat_version,
                                     std::optional<std::uint16_t>& transport_stream_id,
                                     bool& program_limit_reached) {
    if (!valid_psi_section(section, 0x00U, 12U) || (section[5U] & 0xC0U) != 0xC0U ||
        section[6U] > section[7U]) return false;
    if ((section[5U] & 0x01U) == 0U) return true;
    const auto version = static_cast<std::uint8_t>((section[5U] >> 1U) & 0x1FU);
    const auto tsid = static_cast<std::uint16_t>((section[3U] << 8U) | section[4U]);
    if (pat_version && (*pat_version != version || *transport_stream_id != tsid)) return true;
    if (!pat_version) {
        pat_version = version;
        transport_stream_id = tsid;
        pat_last_section = section[7U];
    } else if (*pat_last_section != section[7U]) {
        return false;
    }
    const auto section_number = section[6U];
    if (section_number > *pat_last_section || (section.size() - 12U) % 4U != 0U) return false;
    pat_sections[section_number] = true;
    for (std::size_t cursor = 8U; cursor + 4U <= section.size() - 4U; cursor += 4U) {
        const auto program_number = static_cast<std::uint16_t>((section[cursor] << 8U) | section[cursor + 1U]);
        if (program_number == 0U) continue;
        if ((section[cursor + 2U] & 0xE0U) != 0xE0U) return false;
        const auto pid = transport_pid(section[cursor + 2U], section[cursor + 3U]);
        if (pid < 0x0020U || pid == 0x1FFFU) return false;
        const auto found = std::find_if(programs.begin(), programs.end(), [&](const MpegProgram& program) {
            return program.number == program_number;
        });
        if (found != programs.end()) {
            if (found->pid != pid) return false;
        } else if (programs.size() < kMaximumMpegPrograms) {
            if (std::any_of(programs.begin(), programs.end(), [pid](const MpegProgram& program) {
                    return program.pid == pid;
                })) return false;
            programs.push_back(MpegProgram{program_number, pid});
        } else {
            program_limit_reached = true;
        }
    }
    return true;
}

struct MpegStreamCodec {
    MediaStreamKind kind{MediaStreamKind::data};
    std::string_view name;
    bool subtitle{};
};

[[nodiscard]] bool valid_mpeg_descriptors(std::span<const std::uint8_t> descriptors) noexcept {
    std::size_t cursor{};
    while (cursor < descriptors.size()) {
        if (descriptors.size() - cursor < 2U) return false;
        const auto descriptor_size = static_cast<std::size_t>(descriptors[cursor + 1U]);
        cursor += 2U;
        if (descriptor_size > descriptors.size() - cursor) return false;
        cursor += descriptor_size;
    }
    return true;
}

[[nodiscard]] std::optional<MpegStreamCodec>
mpeg_stream_codec(std::uint8_t stream_type, std::span<const std::uint8_t> descriptors) noexcept {
    if (stream_type == 0x01U) return MpegStreamCodec{MediaStreamKind::video, "MPEG-1 Video", false};
    if (stream_type == 0x02U) return MpegStreamCodec{MediaStreamKind::video, "MPEG-2 Video", false};
    if (stream_type == 0x10U) return MpegStreamCodec{MediaStreamKind::video, "MPEG-4 Visual", false};
    if (stream_type == 0x1BU) return MpegStreamCodec{MediaStreamKind::video, "H.264 / AVC", false};
    if (stream_type == 0x24U) return MpegStreamCodec{MediaStreamKind::video, "HEVC", false};
    if (stream_type == 0x03U) return MpegStreamCodec{MediaStreamKind::audio, "MPEG-1 Audio", false};
    if (stream_type == 0x04U) return MpegStreamCodec{MediaStreamKind::audio, "MPEG-2 Audio", false};
    if (stream_type == 0x0FU) return MpegStreamCodec{MediaStreamKind::audio, "AAC", false};
    if (stream_type == 0x11U) return MpegStreamCodec{MediaStreamKind::audio, "AAC LATM", false};
    if (stream_type == 0x81U) return MpegStreamCodec{MediaStreamKind::audio, "AC-3", false};
    if (stream_type == 0x87U) return MpegStreamCodec{MediaStreamKind::audio, "E-AC-3", false};
    if (stream_type == 0x8AU) return MpegStreamCodec{MediaStreamKind::audio, "DTS", false};

    std::size_t cursor{};
    while (cursor < descriptors.size()) {
        if (descriptors.size() - cursor < 2U) return std::nullopt;
        const auto tag = descriptors[cursor];
        const auto size = static_cast<std::size_t>(descriptors[cursor + 1U]);
        cursor += 2U;
        if (size > descriptors.size() - cursor) return std::nullopt;
        const auto payload = descriptors.subspan(cursor, size);
        if (tag == 0x59U) return MpegStreamCodec{MediaStreamKind::subtitle, "DVB subtitles", true};
        if (tag == 0x6AU) return MpegStreamCodec{MediaStreamKind::audio, "AC-3", false};
        if (tag == 0x7AU) return MpegStreamCodec{MediaStreamKind::audio, "E-AC-3", false};
        if (tag == 0x7BU) return MpegStreamCodec{MediaStreamKind::audio, "DTS", false};
        if (tag == 0x7CU) return MpegStreamCodec{MediaStreamKind::audio, "AAC", false};
        if (tag == 0x05U && payload.size() >= 4U) {
            const std::string_view registration(reinterpret_cast<const char*>(payload.data()), 4U);
            if (registration == "AC-3") return MpegStreamCodec{MediaStreamKind::audio, "AC-3", false};
            if (registration == "EAC3") return MpegStreamCodec{MediaStreamKind::audio, "E-AC-3", false};
            if (registration == "DTS1" || registration == "DTS2" || registration == "DTS3")
                return MpegStreamCodec{MediaStreamKind::audio, "DTS", false};
            if (registration == "HEVC") return MpegStreamCodec{MediaStreamKind::video, "HEVC", false};
            if (registration == "AV01") return MpegStreamCodec{MediaStreamKind::video, "AV1", false};
            if (registration == "Opus") return MpegStreamCodec{MediaStreamKind::audio, "Opus", false};
        }
        cursor += size;
    }
    return std::nullopt;
}

[[nodiscard]] bool parse_pmt_section(std::span<const std::uint8_t> section, MpegProgram& program,
                                     MediaCompatibilityReport& report,
                                     const MediaCompatibilityOptions& options) {
    if (!valid_psi_section(section, 0x02U, 16U) || (section[5U] & 0xC0U) != 0xC0U ||
        section[6U] > section[7U]) return false;
    const auto program_number = static_cast<std::uint16_t>((section[3U] << 8U) | section[4U]);
    if (program_number != program.number || (section[5U] & 0x01U) == 0U) return true;
    const auto version = static_cast<std::uint8_t>((section[5U] >> 1U) & 0x1FU);
    if (program.version_known && program.version != version) return true;
    if (!program.version_known) {
        program.version = version;
        program.version_known = true;
        program.last_section = section[7U];
    } else if (program.last_section != section[7U]) {
        return false;
    }
    const auto section_number = section[6U];
    if (section_number > program.last_section) return false;
    program.sections[section_number] = true;

    if ((section[8U] & 0xE0U) != 0xE0U || (section[10U] & 0xF0U) != 0xF0U) return false;
    std::size_t cursor = 12U + static_cast<std::size_t>(((section[10U] & 0x0FU) << 8U) | section[11U]);
    const auto descriptors_end = section.size() - 4U;
    if (cursor > descriptors_end) return false;
    if (!valid_mpeg_descriptors(section.subspan(12U, cursor - 12U))) return false;
    while (cursor < descriptors_end) {
        if (descriptors_end - cursor < 5U) return false;
        const auto stream_type = section[cursor];
        if ((section[cursor + 1U] & 0xE0U) != 0xE0U ||
            (section[cursor + 3U] & 0xF0U) != 0xF0U) return false;
        const auto elementary_pid = transport_pid(section[cursor + 1U], section[cursor + 2U]);
        if (elementary_pid < 0x0020U || elementary_pid == 0x1FFFU) return false;
        const auto info_length = static_cast<std::size_t>(((section[cursor + 3U] & 0x0FU) << 8U) |
                                                          section[cursor + 4U]);
        cursor += 5U;
        if (info_length > descriptors_end - cursor) return false;
        const auto descriptors = section.subspan(cursor, info_length);
        if (!valid_mpeg_descriptors(descriptors)) return false;
        const auto existing = std::find_if(report.tracks.begin(), report.tracks.end(),
            [&](const MediaTrackReport& track) {
                return track.transport_stream_program_number == program.number &&
                       track.transport_stream_pid == elementary_pid;
            });
        if (existing == report.tracks.end()) {
            if (report.tracks.size() >= options.maximum_tracks) {
                report.track_scan_truncated = true;
            } else {
                MediaStreamKind kind = MediaStreamKind::data;
                const auto codec = mpeg_stream_codec(stream_type, descriptors);
                if (codec) kind = codec->kind;
                MediaTrackReport track;
                initialize_track(track, report.tracks.size() + 1U, kind);
                track.transport_stream_program_number = program.number;
                track.transport_stream_pid = elementary_pid;
                if (codec) {
                    available(track.codec, std::string(codec->name),
                              "Stream type and program-map descriptors identify the codec; packets were not decoded.");
                    if (codec->subtitle) available(track.subtitle_format, std::string(codec->name));
                } else {
                    unsupported(track.codec, "The MPEG transport stream type and descriptors are not mapped by this inspector.");
                }
                report.tracks.push_back(std::move(track));
            }
        }
        cursor += info_length;
    }
    return true;
}

constexpr std::size_t kMaximumMpegElementarySampleBytes = 64U << 10U;

struct MpegPesSample {
    bool started{};
    bool complete{};
    std::vector<std::uint8_t> bytes;
};

[[nodiscard]] std::string_view mpeg_pes_elementary_payload(const MpegPesSample& sample) noexcept {
    const auto bytes = std::span<const std::uint8_t>(sample.bytes);
    if (bytes.size() < 9U || bytes[0U] != 0U || bytes[1U] != 0U || bytes[2U] != 1U ||
        (bytes[6U] & 0xC0U) != 0x80U) return {};
    const auto optional_header_size = static_cast<std::size_t>(bytes[8U]);
    if (optional_header_size > bytes.size() - 9U) return {};
    const auto payload_offset = 9U + optional_header_size;
    return {reinterpret_cast<const char*>(bytes.data() + payload_offset), bytes.size() - payload_offset};
}

void parse_adts_header(std::string_view payload, MediaTrackReport& track) {
    static constexpr std::array<std::uint32_t, 13U> sample_rates{
        96'000U, 88'200U, 64'000U, 48'000U, 44'100U, 32'000U, 24'000U,
        22'050U, 16'000U, 12'000U, 11'025U, 8'000U, 7'350U};
    static constexpr std::array<std::uint32_t, 8U> channels{0U, 1U, 2U, 3U, 4U, 5U, 6U, 8U};
    static constexpr std::array<std::string_view, 3U> profiles{
        "AAC Main", "AAC Low Complexity (LC)", "AAC Scalable Sample Rate"};

    for (std::size_t offset = 0U; offset + 7U <= payload.size(); ++offset) {
        const auto first = u8(payload, offset);
        const auto second = u8(payload, offset + 1U);
        if (first != 0xFFU || (second & 0xF6U) != 0xF0U) continue;
        const auto profile = static_cast<std::size_t>((u8(payload, offset + 2U) >> 6U) & 0x03U);
        const auto frequency_index = static_cast<std::size_t>((u8(payload, offset + 2U) >> 2U) & 0x0FU);
        if (frequency_index >= sample_rates.size()) return;
        const auto channel_config = static_cast<std::size_t>(
            ((u8(payload, offset + 2U) & 0x01U) << 2U) | ((u8(payload, offset + 3U) >> 6U) & 0x03U));
        const std::size_t header_bytes = (second & 0x01U) != 0U ? 7U : 9U;
        if (channel_config >= channels.size() || payload.size() - offset < header_bytes) return;
        const auto frame_bytes = static_cast<std::size_t>(
            ((u8(payload, offset + 3U) & 0x03U) << 11U) |
            (u8(payload, offset + 4U) << 3U) | (u8(payload, offset + 5U) >> 5U));
        if (frame_bytes < header_bytes) return;

        if (profile < profiles.size()) available(track.profile, std::string(profiles[profile]));
        else unavailable(track.profile, "The ADTS profile field uses reserved value 3.");
        available(track.sample_rate_hz, sample_rates[frequency_index]);
        if (channels[channel_config] != 0U) {
            available(track.channel_count, channels[channel_config]);
            available(track.audio_layout, audio_layout(channels[channel_config]));
        } else {
            unavailable(track.audio_layout,
                        "The AAC ADTS channel configuration is program-defined and requires a Program Config Element.");
        }
        return;
    }
}

void parse_mpeg_audio_header(std::string_view payload, MediaTrackReport& track) {
    static constexpr std::array<std::uint32_t, 3U> base_rates{44'100U, 48'000U, 32'000U};
    static constexpr std::array<std::uint16_t, 16U> mpeg1_layer1_bitrates{
        0U, 32U, 64U, 96U, 128U, 160U, 192U, 224U, 256U, 288U, 320U, 352U, 384U, 416U, 448U, 0U};
    static constexpr std::array<std::uint16_t, 16U> mpeg1_layer2_bitrates{
        0U, 32U, 48U, 56U, 64U, 80U, 96U, 112U, 128U, 160U, 192U, 224U, 256U, 320U, 384U, 0U};
    static constexpr std::array<std::uint16_t, 16U> mpeg1_layer3_bitrates{
        0U, 32U, 40U, 48U, 56U, 64U, 80U, 96U, 112U, 128U, 160U, 192U, 224U, 256U, 320U, 0U};
    static constexpr std::array<std::uint16_t, 16U> mpeg2_layer1_bitrates{
        0U, 32U, 48U, 56U, 64U, 80U, 96U, 112U, 128U, 144U, 160U, 176U, 192U, 224U, 256U, 0U};
    static constexpr std::array<std::uint16_t, 16U> mpeg2_layer23_bitrates{
        0U, 8U, 16U, 24U, 32U, 40U, 48U, 56U, 64U, 80U, 96U, 112U, 128U, 144U, 160U, 0U};
    static constexpr std::array<std::string_view, 3U> layer_names{"Layer III", "Layer II", "Layer I"};

    for (std::size_t offset = 0U; offset + 4U <= payload.size(); ++offset) {
        const auto first = u8(payload, offset);
        const auto second = u8(payload, offset + 1U);
        const auto third = u8(payload, offset + 2U);
        const auto fourth = u8(payload, offset + 3U);
        if (first != 0xFFU || (second & 0xE0U) != 0xE0U) continue;
        const auto version = static_cast<std::uint8_t>((second >> 3U) & 0x03U);
        const auto layer = static_cast<std::uint8_t>((second >> 1U) & 0x03U);
        const auto bitrate_index = static_cast<std::size_t>((third >> 4U) & 0x0FU);
        const auto frequency_index = static_cast<std::size_t>((third >> 2U) & 0x03U);
        if (version == 1U || layer == 0U || bitrate_index == 0U || bitrate_index == 15U ||
            frequency_index == 3U) continue;

        const auto& bitrates = version == 3U
            ? (layer == 3U ? mpeg1_layer1_bitrates : (layer == 2U ? mpeg1_layer2_bitrates : mpeg1_layer3_bitrates))
            : (layer == 3U ? mpeg2_layer1_bitrates : mpeg2_layer23_bitrates);
        if (bitrates[bitrate_index] == 0U) continue;
        auto rate = base_rates[frequency_index];
        if (version == 2U) rate /= 2U;
        else if (version == 0U) rate /= 4U;
        available(track.sample_rate_hz, rate);
        available(track.profile, std::string(version == 3U ? "MPEG-1 " : (version == 2U ? "MPEG-2 " : "MPEG-2.5 ")) +
                                std::string(layer_names[layer - 1U]));
        const auto channel_mode = static_cast<std::uint8_t>((fourth >> 6U) & 0x03U);
        const auto channel_count = channel_mode == 3U ? 1U : 2U;
        available(track.channel_count, channel_count);
        available(track.audio_layout, audio_layout(channel_count));
        return;
    }
}

void parse_mpeg_video_sequence_header(std::string_view payload, MediaTrackReport& track) {
    static constexpr std::array<MediaRational, 16U> frame_rates{{
        {0U, 1U}, {24'000U, 1'001U}, {24U, 1U}, {25U, 1U}, {30'000U, 1'001U},
        {30U, 1U}, {50U, 1U}, {60'000U, 1'001U}, {60U, 1U}, {0U, 1U}, {0U, 1U},
        {0U, 1U}, {0U, 1U}, {0U, 1U}, {0U, 1U}, {0U, 1U}}};
    for (std::size_t offset = 0U; offset + 8U <= payload.size(); ++offset) {
        if (u8(payload, offset) != 0U || u8(payload, offset + 1U) != 0U ||
            u8(payload, offset + 2U) != 1U || u8(payload, offset + 3U) != 0xB3U) continue;
        const auto width = static_cast<std::uint32_t>((u8(payload, offset + 4U) << 4U) |
                                                      (u8(payload, offset + 5U) >> 4U));
        const auto height = static_cast<std::uint32_t>(((u8(payload, offset + 5U) & 0x0FU) << 8U) |
                                                       u8(payload, offset + 6U));
        const auto rate_code = static_cast<std::size_t>(u8(payload, offset + 7U) & 0x0FU);
        if (width == 0U || height == 0U) return;
        available(track.width, width);
        available(track.height, height);
        if (rate_code != 0U && frame_rates[rate_code].numerator != 0U)
            available(track.frame_rate, frame_rates[rate_code], "MPEG sequence-header frame-rate code.");
        return;
    }
}

[[nodiscard]] std::pair<std::size_t, std::size_t> find_annex_b_start_code(
    std::string_view bytes, std::size_t begin) noexcept {
    for (std::size_t offset = begin; offset + 3U <= bytes.size(); ++offset) {
        if (u8(bytes, offset) != 0U || u8(bytes, offset + 1U) != 0U) continue;
        if (u8(bytes, offset + 2U) == 1U) return {offset, 3U};
        if (offset + 4U <= bytes.size() && u8(bytes, offset + 2U) == 0U && u8(bytes, offset + 3U) == 1U)
            return {offset, 4U};
    }
    return {bytes.size(), 0U};
}

void parse_h264_annex_b_sequence_parameter_set(std::string_view payload, MediaTrackReport& track) {
    auto [start, prefix_bytes] = find_annex_b_start_code(payload, 0U);
    while (prefix_bytes != 0U) {
        const auto nal_begin = start + prefix_bytes;
        const auto [next_start, next_prefix_bytes] = find_annex_b_start_code(payload, nal_begin);
        const auto nal_end = next_prefix_bytes == 0U ? payload.size() : next_start;
        if (nal_end > nal_begin && (u8(payload, nal_begin) & 0x1FU) == 7U) {
            parse_avc_sps(payload.substr(nal_begin, nal_end - nal_begin), track);
            return;
        }
        start = next_start;
        prefix_bytes = next_prefix_bytes;
    }
}

void inspect_mpeg_pes_samples(MediaCompatibilityReport& report, const std::vector<MpegPesSample>& samples) {
    for (std::size_t index = 0U; index < report.tracks.size() && index < samples.size(); ++index) {
        auto& track = report.tracks[index];
        auto sample_index = index;
        if (track.transport_stream_pid) {
            for (std::size_t prior = 0U; prior < index; ++prior) {
                if (report.tracks[prior].transport_stream_pid == track.transport_stream_pid) {
                    sample_index = prior;
                    break;
                }
            }
        }
        const auto payload = mpeg_pes_elementary_payload(samples[sample_index]);
        if (payload.empty()) continue;
        if (track.codec.value == "AAC") parse_adts_header(payload, track);
        else if (track.codec.value == "MPEG-1 Audio" || track.codec.value == "MPEG-2 Audio")
            parse_mpeg_audio_header(payload, track);
        else if (track.codec.value == "MPEG-1 Video" || track.codec.value == "MPEG-2 Video")
            parse_mpeg_video_sequence_header(payload, track);
        else if (track.codec.value == "H.264 / AVC") parse_h264_annex_b_sequence_parameter_set(payload, track);
    }
}

[[nodiscard]] OperationResult<bool> parse_mpeg_ts(std::string_view bytes, MediaCompatibilityReport& report,
                                                  const MediaCompatibilityOptions& options,
                                                  std::stop_token cancellation) {
    if (bytes.size() % kMpegTransportPacketBytes != 0U)
        return invalid("The MPEG transport stream ends with an incomplete 188-byte packet.");
    const auto packet_count = bytes.size() / kMpegTransportPacketBytes;
    const auto packets_to_scan = std::min(packet_count, options.maximum_boxes_or_chunks);
    MpegPsiAssembler pat_assembler;
    std::vector<MpegProgram> programs;
    programs.reserve(std::min(options.maximum_tracks, kMaximumMpegPrograms));
    std::array<bool, 256U> pat_sections{};
    std::optional<std::uint8_t> pat_last_section;
    std::optional<std::uint8_t> pat_version;
    std::optional<std::uint16_t> transport_stream_id;
    bool program_limit_reached{};
    const auto packet_payload = [&](std::size_t packet_offset, std::uint16_t& pid,
                                    bool& payload_unit_start, std::size_t& payload_offset) {
        if (u8(bytes, packet_offset) != 0x47U || (u8(bytes, packet_offset + 1U) & 0x80U) != 0U) return false;
        const auto header2 = u8(bytes, packet_offset + 1U);
        const auto control = static_cast<std::uint8_t>((u8(bytes, packet_offset + 3U) >> 4U) & 0x03U);
        if (control == 0U) return false;
        pid = transport_pid(header2, u8(bytes, packet_offset + 2U));
        payload_unit_start = (header2 & 0x40U) != 0U;
        payload_offset = 4U;
        if ((control & 0x02U) != 0U) {
            const auto adaptation_size = static_cast<std::size_t>(u8(bytes, packet_offset + payload_offset));
            if (adaptation_size > kMpegTransportPacketBytes - payload_offset - 1U) return false;
            payload_offset += adaptation_size + 1U;
        }
        return (control & 0x01U) != 0U;
    };

    for (std::size_t packet = 0U; packet < packets_to_scan; ++packet) {
        if (cancellation.stop_requested()) return cancelled();
        const auto offset = packet * kMpegTransportPacketBytes;
        ++report.boxes_or_chunks_examined;
        std::uint16_t pid{};
        bool unit_start{};
        std::size_t payload_offset{};
        const bool has_payload = packet_payload(offset, pid, unit_start, payload_offset);
        if (u8(bytes, offset) != 0x47U || (u8(bytes, offset + 1U) & 0x80U) != 0U ||
            ((u8(bytes, offset + 3U) >> 4U) & 0x03U) == 0U)
            return invalid("The MPEG transport stream contains a malformed packet header or sync byte.");
        const auto control = static_cast<std::uint8_t>((u8(bytes, offset + 3U) >> 4U) & 0x03U);
        if ((control & 0x02U) != 0U) {
            const auto adaptation_size = static_cast<std::size_t>(u8(bytes, offset + 4U));
            if (adaptation_size > kMpegTransportPacketBytes - 5U)
                return invalid("The MPEG transport stream adaptation field exceeds its packet boundary.");
        }
        if (!has_payload || pid != 0U) continue;
        std::vector<std::vector<std::uint8_t>> sections;
        if (!feed_psi_packet(pat_assembler, bytes, offset, payload_offset, unit_start, sections))
            return invalid("The MPEG transport stream PAT section framing is malformed.");
        for (const auto& section : sections) {
            if (!parse_pat_section(section, programs, pat_sections, pat_last_section,
                                   pat_version, transport_stream_id, program_limit_reached))
                return invalid("The MPEG transport stream PAT section is invalid.");
        }
    }
    if (packets_to_scan < packet_count || program_limit_reached) report.structure_scan_truncated = true;
    if (!pat_version || !pat_last_section) {
        unavailable(report.stream_inventory,
                    "Transport packets are valid, but no complete current Program Association Table was found within configured limits.");
        return true;
    }
    bool pat_complete = true;
    for (std::size_t index = 0U; index <= *pat_last_section; ++index) pat_complete &= pat_sections[index];

    std::array<std::int16_t, 8'192U> program_by_pid{};
    program_by_pid.fill(-1);
    for (std::size_t index = 0U; index < programs.size(); ++index)
        program_by_pid[programs[index].pid] = static_cast<std::int16_t>(index);
    std::array<MpegPsiAssembler, kMaximumMpegPrograms> pmt_assemblers;
    const auto pmt_packets_to_scan = packets_to_scan;
    for (std::size_t packet = 0U; packet < pmt_packets_to_scan; ++packet) {
        if (cancellation.stop_requested()) return cancelled();
        const auto offset = packet * kMpegTransportPacketBytes;
        std::uint16_t pid{};
        bool unit_start{};
        std::size_t payload_offset{};
        const bool has_payload = packet_payload(offset, pid, unit_start, payload_offset);
        const auto program_index = program_by_pid[pid];
        if (!has_payload || program_index < 0) continue;
        std::vector<std::vector<std::uint8_t>> sections;
        auto& assembler = pmt_assemblers[static_cast<std::size_t>(program_index)];
        if (!feed_psi_packet(assembler, bytes, offset, payload_offset, unit_start, sections))
            return invalid("The MPEG transport stream PMT section framing is malformed.");
        for (const auto& section : sections) {
            if (!parse_pmt_section(section, programs[static_cast<std::size_t>(program_index)],
                                   report, options))
                return invalid("The MPEG transport stream PMT section is invalid.");
        }
    }

    std::array<std::int16_t, 8'192U> track_by_pid{};
    track_by_pid.fill(-1);
    for (std::size_t index = 0U; index < report.tracks.size(); ++index) {
        if (report.tracks[index].transport_stream_pid &&
            track_by_pid[*report.tracks[index].transport_stream_pid] < 0)
            track_by_pid[*report.tracks[index].transport_stream_pid] = static_cast<std::int16_t>(index);
    }
    std::vector<MpegPesSample> pes_samples(report.tracks.size());
    for (std::size_t packet = 0U; packet < packets_to_scan; ++packet) {
        if (cancellation.stop_requested()) return cancelled();
        const auto offset = packet * kMpegTransportPacketBytes;
        std::uint16_t pid{};
        bool unit_start{};
        std::size_t payload_offset{};
        if (!packet_payload(offset, pid, unit_start, payload_offset)) continue;
        const auto track_index = track_by_pid[pid];
        if (track_index < 0) continue;
        auto& sample = pes_samples[static_cast<std::size_t>(track_index)];
        if (unit_start) {
            if (sample.started) sample.complete = true;
            else sample.started = true;
        }
        if (!sample.started || sample.complete || payload_offset >= kMpegTransportPacketBytes) continue;
        const auto sample_bytes = std::min(kMaximumMpegElementarySampleBytes - sample.bytes.size(),
                                           kMpegTransportPacketBytes - payload_offset);
        for (std::size_t index = 0U; index < sample_bytes; ++index)
            sample.bytes.push_back(u8(bytes, offset + payload_offset + index));
        if (sample.bytes.size() == kMaximumMpegElementarySampleBytes) sample.complete = true;
    }
    inspect_mpeg_pes_samples(report, pes_samples);

    bool pmt_complete = true;
    for (const auto& program : programs) {
        if (!program.version_known) {
            pmt_complete = false;
            continue;
        }
        for (std::size_t index = 0U; index <= program.last_section; ++index)
            pmt_complete &= program.sections[index];
    }
    if (report.structure_scan_truncated || report.track_scan_truncated || !pat_complete || !pmt_complete) {
        report.structure_scan_truncated |= !pat_complete || !pmt_complete;
        unavailable(report.stream_inventory,
                    "The MPEG transport stream program and track inventory is partial because a table or configured scan limit was incomplete.");
    } else {
        available(report.stream_inventory, true,
                  "Program Association and Program Map tables identify stream types and descriptors; bounded PES headers may expose selected codec properties, but encoded packets are not decoded.");
    }
    return true;
}

struct EbmlElement {
    std::uint32_t id{};
    std::size_t start{};
    std::size_t payload{};
    std::size_t end{};
    bool unknown_size{};
};

[[nodiscard]] unsigned int vint_length(std::uint8_t first) noexcept {
    for (unsigned int length = 1U; length <= 8U; ++length) {
        if ((first & (0x80U >> (length - 1U))) != 0U) return length;
    }
    return 0U;
}

[[nodiscard]] bool read_ebml_element(std::string_view bytes, std::size_t cursor, std::size_t parent_end,
                                     EbmlElement& element) noexcept {
    if (cursor >= parent_end || parent_end > bytes.size()) return false;
    const auto id_length = vint_length(u8(bytes, cursor));
    if (id_length == 0U || id_length > 4U || parent_end - cursor < id_length + 1U) return false;
    std::uint32_t id{};
    for (unsigned int index = 0U; index < id_length; ++index) id = (id << 8U) | u8(bytes, cursor + index);
    const auto size_offset = cursor + id_length;
    const auto size_length = vint_length(u8(bytes, size_offset));
    if (size_length == 0U || size_length > 8U || parent_end - size_offset < size_length) return false;
    const auto marker = static_cast<std::uint8_t>(0x80U >> (size_length - 1U));
    std::uint64_t size = u8(bytes, size_offset) & static_cast<std::uint8_t>(marker - 1U);
    for (unsigned int index = 1U; index < size_length; ++index)
        size = (size << 8U) | u8(bytes, size_offset + index);
    const auto maximum = (std::uint64_t{1U} << (7U * size_length)) - 1U;
    const bool unknown_size = size == maximum;
    const auto payload = size_offset + size_length;
    if (unknown_size) {
        element = EbmlElement{id, cursor, payload, parent_end, true};
        return true;
    }
    if (size > parent_end - payload) return false;
    element = EbmlElement{id, cursor, payload, payload + static_cast<std::size_t>(size), false};
    return true;
}

[[nodiscard]] std::optional<std::uint64_t> ebml_unsigned(std::string_view bytes,
                                                          const EbmlElement& element) noexcept {
    const auto size = element.end - element.payload;
    if (size == 0U || size > 8U) return std::nullopt;
    std::uint64_t value{};
    for (std::size_t index = element.payload; index < element.end; ++index)
        value = (value << 8U) | u8(bytes, index);
    return value;
}

[[nodiscard]] std::optional<double> ebml_float(std::string_view bytes,
                                                const EbmlElement& element) noexcept {
    const auto size = element.end - element.payload;
    if (size == 4U) {
        const float value = std::bit_cast<float>(u32be(bytes, element.payload));
        if (std::isfinite(value)) return static_cast<double>(value);
    } else if (size == 8U) {
        std::uint64_t bits{};
        for (std::size_t index = element.payload; index < element.end; ++index)
            bits = (bits << 8U) | u8(bytes, index);
        const double value = std::bit_cast<double>(bits);
        if (std::isfinite(value)) return value;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string_view> ebml_codec_name(std::string_view id,
                                                               MediaStreamKind kind) noexcept {
    if (kind == MediaStreamKind::video) {
        if (id == "V_MPEG4/ISO/AVC") return "H.264 / AVC";
        if (id == "V_MPEGH/ISO/HEVC") return "HEVC";
        if (id == "V_AV1") return "AV1";
        if (id == "V_VP8") return "VP8";
        if (id == "V_VP9") return "VP9";
        if (id == "V_MPEG4/ISO/ASP") return "MPEG-4 Visual";
        if (id == "V_THEORA") return "Theora";
        if (id == "V_UNCOMPRESSED") return "Uncompressed video";
    } else if (kind == MediaStreamKind::audio) {
        if (id == "A_AAC") return "AAC";
        if (id == "A_OPUS") return "Opus";
        if (id == "A_VORBIS") return "Vorbis";
        if (id == "A_FLAC") return "FLAC";
        if (id == "A_MPEG/L3") return "MP3";
        if (id == "A_MPEG/L2") return "MP2";
        if (id == "A_AC3") return "AC-3";
        if (id == "A_EAC3") return "E-AC-3";
        if (id == "A_TRUEHD") return "Dolby TrueHD";
        if (id == "A_DTS" || id == "A_DTS/EXPRESS" || id == "A_DTS/LOSSLESS") return "DTS";
        if (id == "A_PCM/INT/LIT") return "PCM";
        if (id == "A_PCM/FLOAT/IEEE") return "IEEE floating-point audio";
        if (id == "A_ALAC") return "ALAC";
        if (id == "A_WAVPACK4") return "WavPack";
    } else if (kind == MediaStreamKind::subtitle) {
        if (id == "S_TEXT/UTF8") return "SubRip (SRT)";
        if (id == "S_TEXT/ASS") return "Advanced SubStation Alpha";
        if (id == "S_TEXT/SSA") return "SubStation Alpha";
        if (id == "S_TEXT/WEBVTT") return "WebVTT";
        if (id == "S_HDMV/PGS") return "Presentation Graphics Stream";
    }
    return std::nullopt;
}

void set_unavailable_tracks(MediaCompatibilityReport& report, std::string explanation);

[[nodiscard]] OperationResult<bool> parse_ebml(std::string_view bytes, MediaCompatibilityReport& report,
                                               const MediaCompatibilityOptions& options,
                                               std::stop_token cancellation) {
    const auto document_type = ebml_document_type(bytes);
    if (document_type != "webm" && document_type != "matroska")
        return invalid("The EBML document type is missing or unsupported.");
    const bool webm = document_type == "webm";
    report.container_kind = webm ? MediaContainerKind::webm : MediaContainerKind::matroska;
    available(report.container, std::string(to_string(report.container_kind)));

    bool malformed = false;
    bool limit_reached = false;
    const auto next_element = [&](std::size_t& cursor, std::size_t end, EbmlElement& element) {
        if (report.boxes_or_chunks_examined >= options.maximum_boxes_or_chunks) {
            report.structure_scan_truncated = true;
            limit_reached = true;
            return false;
        }
        if (!read_ebml_element(bytes, cursor, end, element)) {
            malformed = true;
            return false;
        }
        ++report.boxes_or_chunks_examined;
        cursor = element.end;
        return true;
    };

    if (options.maximum_container_depth < 2U || options.maximum_boxes_or_chunks == 0U) {
        report.structure_scan_truncated = true;
        set_unavailable_tracks(report, "The configured depth or element limit is too small to enumerate EBML tracks.");
        return true;
    }

    EbmlElement header;
    std::size_t cursor = 0U;
    if (!next_element(cursor, bytes.size(), header) || header.id != 0x1A45DFA3U || header.unknown_size)
        return invalid("The EBML header is malformed.");
    cursor = header.end;

    std::optional<EbmlElement> segment;
    while (cursor < bytes.size()) {
        if (cancellation.stop_requested()) return cancelled();
        EbmlElement element;
        if (!next_element(cursor, bytes.size(), element)) break;
        if (element.id == 0x18538067U) {
            segment = element;
            break;
        }
    }
    if (malformed) return invalid("The EBML top-level element framing is malformed.");
    if (!segment) {
        if (limit_reached) {
            set_unavailable_tracks(report, "The configured element limit was reached before the EBML Segment was found.");
            return true;
        }
        return invalid("The EBML Segment element is missing.");
    }

    std::optional<EbmlElement> tracks_element;
    cursor = segment->payload;
    while (cursor < segment->end) {
        if (cancellation.stop_requested()) return cancelled();
        EbmlElement element;
        if (!next_element(cursor, segment->end, element)) break;
        if (element.id == 0x1654AE6BU) {
            tracks_element = element;
            break;
        }
    }
    if (malformed) return invalid("The EBML Segment contains malformed element framing.");
    if (!tracks_element || limit_reached) {
        if (!tracks_element)
            set_unavailable_tracks(report, "The EBML Segment has no readable Tracks element within configured limits.");
        else
            set_unavailable_tracks(report, "The configured element limit stopped the EBML track scan.");
        return true;
    }

    std::size_t track_cursor = tracks_element->payload;
    while (track_cursor < tracks_element->end) {
        if (cancellation.stop_requested()) return cancelled();
        EbmlElement entry;
        if (!next_element(track_cursor, tracks_element->end, entry)) break;
        if (entry.id != 0xAEU) continue;
        if (report.tracks.size() >= options.maximum_tracks) {
            report.track_scan_truncated = true;
            break;
        }

        std::optional<std::uint64_t> track_type;
        std::optional<std::uint64_t> default_duration_ns;
        std::optional<std::uint64_t> pixel_width;
        std::optional<std::uint64_t> pixel_height;
        std::optional<std::uint64_t> channels;
        std::optional<std::uint64_t> bit_depth;
        std::optional<double> sample_rate;
        std::string_view codec_id;
        std::string_view codec_private;
        std::size_t entry_cursor = entry.payload;
        while (entry_cursor < entry.end) {
            if (cancellation.stop_requested()) return cancelled();
            EbmlElement child;
            if (!next_element(entry_cursor, entry.end, child)) break;
            if (child.id == 0x83U) track_type = ebml_unsigned(bytes, child);
            else if (child.id == 0x86U) {
                if (child.end - child.payload <= 256U) codec_id = bytes.substr(child.payload, child.end - child.payload);
                else malformed = true;
            } else if (child.id == 0x23E383U) default_duration_ns = ebml_unsigned(bytes, child);
            else if (child.id == 0x63A2U) {
                if (child.end - child.payload <= kMaxEsdsBytes) codec_private = bytes.substr(child.payload, child.end - child.payload);
            } else if (child.id == 0xE0U || child.id == 0xE1U) {
                if (options.maximum_container_depth < 3U) {
                    report.structure_scan_truncated = true;
                    continue;
                }
                std::size_t nested_cursor = child.payload;
                while (nested_cursor < child.end) {
                    if (cancellation.stop_requested()) return cancelled();
                    EbmlElement nested;
                    if (!next_element(nested_cursor, child.end, nested)) break;
                    if (child.id == 0xE0U && nested.id == 0xB0U) pixel_width = ebml_unsigned(bytes, nested);
                    else if (child.id == 0xE0U && nested.id == 0xBAU) pixel_height = ebml_unsigned(bytes, nested);
                    else if (child.id == 0xE1U && nested.id == 0x9FU) channels = ebml_unsigned(bytes, nested);
                    else if (child.id == 0xE1U && nested.id == 0xB5U) sample_rate = ebml_float(bytes, nested);
                    else if (nested.id == 0x6264U) bit_depth = ebml_unsigned(bytes, nested);
                    else if (child.id == 0xE0U && nested.id == 0x55B0U) {
                        if (options.maximum_container_depth < 4U) {
                            report.structure_scan_truncated = true;
                            continue;
                        }
                        std::size_t color_cursor = nested.payload;
                        while (color_cursor < nested.end) {
                            if (cancellation.stop_requested()) return cancelled();
                            EbmlElement color;
                            if (!next_element(color_cursor, nested.end, color)) break;
                            if (color.id == 0x6264U) bit_depth = ebml_unsigned(bytes, color);
                        }
                        if (malformed || limit_reached) break;
                    }
                    if (malformed || limit_reached) break;
                }
            }
            if (malformed || limit_reached) break;
        }
        if (malformed || limit_reached) break;

        MediaStreamKind kind = MediaStreamKind::unknown;
        if (track_type == 1U) kind = MediaStreamKind::video;
        else if (track_type == 2U) kind = MediaStreamKind::audio;
        else if (track_type == 17U) kind = MediaStreamKind::subtitle;
        MediaTrackReport track;
        initialize_track(track, report.tracks.size() + 1U, kind);
        if (const auto codec = ebml_codec_name(codec_id, kind)) {
            available(track.codec, std::string(*codec), "Codec ID mapped from EBML track metadata; the encoded stream was not decoded.");
        } else if (!codec_id.empty()) {
            unsupported(track.codec, "The EBML codec ID is not mapped by this inspector.");
        }

        if (kind == MediaStreamKind::video) {
            if (pixel_width && *pixel_width > 0U && *pixel_width <= 16'384U)
                available(track.width, static_cast<std::uint32_t>(*pixel_width));
            else if (pixel_width) unsupported(track.width, "The EBML pixel width is outside the supported range.");
            if (pixel_height && *pixel_height > 0U && *pixel_height <= 16'384U)
                available(track.height, static_cast<std::uint32_t>(*pixel_height));
            else if (pixel_height) unsupported(track.height, "The EBML pixel height is outside the supported range.");
            if (default_duration_ns && *default_duration_ns > 0U && *default_duration_ns <= 1'000'000'000U)
                available(track.frame_rate, reduce_rational(1'000'000'000U, *default_duration_ns),
                         "Frame rate is derived from the track DefaultDuration value.");
            if (bit_depth && *bit_depth > 0U && *bit_depth <= 64U)
                available(track.bit_depth, static_cast<std::uint32_t>(*bit_depth));
            if (codec_id == "V_MPEG4/ISO/AVC" && !codec_private.empty()) parse_avcc(codec_private, track);
            else if (codec_id == "V_MPEGH/ISO/HEVC" && !codec_private.empty()) parse_hvcc(codec_private, track);
            else if (codec_id == "V_AV1" && !codec_private.empty()) parse_av1c(codec_private, track);
        } else if (kind == MediaStreamKind::audio) {
            if (sample_rate && *sample_rate >= 1.0 && *sample_rate <= 768'000.0 &&
                std::abs(*sample_rate - std::round(*sample_rate)) < 0.001)
                available(track.sample_rate_hz, static_cast<std::uint32_t>(std::llround(*sample_rate)));
            else if (sample_rate) unsupported(track.sample_rate_hz, "The EBML sampling frequency is outside the supported integer range.");
            if (channels && *channels > 0U && *channels <= 1'024U)
                available(track.channel_count, static_cast<std::uint32_t>(*channels));
            else if (channels) unsupported(track.channel_count, "The EBML channel count is outside the supported range.");
            if (bit_depth && *bit_depth > 0U && *bit_depth <= 64U)
                available(track.bit_depth, static_cast<std::uint32_t>(*bit_depth));
            if (codec_id == "A_AAC" && !codec_private.empty()) parse_audio_specific_config(codec_private, track);
        } else if (kind == MediaStreamKind::subtitle) {
            if (const auto codec = ebml_codec_name(codec_id, kind)) available(track.subtitle_format, std::string(*codec));
            else if (!codec_id.empty()) unsupported(track.subtitle_format, "The EBML subtitle codec is not mapped by this inspector.");
        }
        report.tracks.push_back(std::move(track));
    }

    if (malformed) return invalid("An EBML track entry contains malformed element framing or values.");
    if (limit_reached) report.structure_scan_truncated = true;
    if (track_cursor < tracks_element->end && report.tracks.size() >= options.maximum_tracks)
        report.track_scan_truncated = true;
    if (report.tracks.empty()) {
        unavailable(report.stream_inventory, "No EBML TrackEntry metadata was available within configured limits.");
    } else if (report.structure_scan_truncated || report.track_scan_truncated) {
        unavailable(report.stream_inventory, "The EBML stream inventory is partial because a configured scan limit was reached.");
    } else {
        available(report.stream_inventory, true,
                  "EBML track metadata and selected codec configuration fields were inspected; packets were not decoded.");
    }
    return true;
}

void set_unavailable_tracks(MediaCompatibilityReport& report, std::string explanation) {
    unavailable(report.stream_inventory, std::move(explanation));
}

void recommend(MediaCompatibilityReport& report, MediaTargetPreset target) {
    const bool target_mp4 = target == MediaTargetPreset::broad_mp4;
    const std::string target_name = target_mp4 ? "MP4" : "WebM";
    MediaRecommendation recommendation;
    recommendation.target_container = target_name;
    if (report.stream_inventory.status != MediaFieldStatus::available || report.tracks.empty() ||
        report.track_scan_truncated || report.structure_scan_truncated) {
        recommendation.kind = MediaCorrectionKind::external_probe_required;
        recommendation.explanation = "The stream inventory is incomplete. Probe the source with a full media parser before choosing a remux or transcode.";
        report.recommendation = std::move(recommendation);
        return;
    }

    bool unknown_codec = false;
    bool container_remux = (target_mp4 && report.container.value && report.container.value->find("MP4") == std::string::npos) ||
                           (!target_mp4 && (!report.container.value || report.container.value->find("WebM") == std::string::npos));
    for (const auto& track : report.tracks) {
        if (track.kind == MediaStreamKind::data) {
            if (track.codec.status == MediaFieldStatus::unsupported ||
                track.codec.status == MediaFieldStatus::unavailable) unknown_codec = true;
            continue;
        }
        if (track.kind == MediaStreamKind::unknown) {
            unknown_codec = true;
            continue;
        }
        if (track.codec.status != MediaFieldStatus::available || !track.codec.value) {
            unknown_codec = true;
            continue;
        }
        if (track.kind == MediaStreamKind::video &&
            (track.profile.status == MediaFieldStatus::unsupported ||
             track.level.status == MediaFieldStatus::unsupported ||
             track.bit_depth.status == MediaFieldStatus::unsupported ||
             track.chroma_subsampling.status == MediaFieldStatus::unsupported)) {
            unknown_codec = true;
            continue;
        }
        const auto& codec = *track.codec.value;
        bool compatible = false;
        if (track.kind == MediaStreamKind::video) {
            compatible = target_mp4 ? codec == "H.264 / AVC" : (codec == "VP8" || codec == "VP9" || codec == "AV1");
            if (compatible && target_mp4) {
                if (track.bit_depth.value && *track.bit_depth.value > 8U) compatible = false;
                if (track.chroma_subsampling.value && *track.chroma_subsampling.value != "4:2:0") compatible = false;
                if (track.profile.value && (track.profile.value->find("10") != std::string::npos ||
                                             track.profile.value->find("4:2:2") != std::string::npos ||
                                             track.profile.value->find("4:4:4") != std::string::npos)) compatible = false;
                if (track.level.value && h264_level_exceeds_4_2(*track.level.value)) compatible = false;
            }
        } else if (track.kind == MediaStreamKind::audio) {
            compatible = target_mp4 ? (codec == "AAC / MPEG-4 Audio" || codec == "AAC" || codec == "MP3")
                                    : (codec == "Opus" || codec == "Vorbis");
        } else if (track.kind == MediaStreamKind::subtitle) {
            compatible = target_mp4 ? (codec == "3GPP Timed Text" || codec == "WebVTT" || codec == "TTML")
                                    : codec == "WebVTT";
        }
        if (!compatible) recommendation.affected_track_indexes.push_back(track.index);
    }
    if (unknown_codec) {
        recommendation.kind = MediaCorrectionKind::external_probe_required;
        recommendation.affected_track_indexes.clear();
        recommendation.explanation = "At least one stream codec is unavailable or unsupported. Identify every stream before changing the container or encoding.";
    } else if (!recommendation.affected_track_indexes.empty()) {
        recommendation.kind = MediaCorrectionKind::convert_selected_streams;
        recommendation.container_remux_also_required = container_remux;
        recommendation.explanation = "Convert only the listed incompatible streams and copy compatible streams unchanged; remux into the target container if needed.";
    } else if (container_remux) {
        recommendation.kind = MediaCorrectionKind::remux_container;
        recommendation.explanation = "The recognized codecs can be copied into the target container. Check any unavailable profile or level details against the destination before delivery.";
    } else {
        recommendation.kind = MediaCorrectionKind::no_change;
        recommendation.explanation = "The inspected container and streams fit the selected target; no correction is indicated.";
    }
    report.recommendation = std::move(recommendation);
}

[[nodiscard]] OperationResult<bool> validate_options(const MediaCompatibilityOptions& options,
                                                     std::size_t input_size) {
    if (options.maximum_input_bytes == 0U || options.maximum_input_bytes > kMediaCompatibilityDoctorMaximumInputBytes) {
        return invalid("Maximum media input size must be between 1 byte and 256 MiB.");
    }
    if (input_size > options.maximum_input_bytes) return invalid("Media input exceeds the configured size limit.");
    if (options.maximum_tracks == 0U || options.maximum_tracks > kMediaCompatibilityDoctorMaximumTracks) {
        return invalid("Maximum track count must be between 1 and 128.");
    }
    if (options.maximum_boxes_or_chunks == 0U || options.maximum_boxes_or_chunks > kMediaCompatibilityDoctorMaximumBoxes) {
        return invalid("Maximum box or chunk count must be between 1 and 100000.");
    }
    if (options.maximum_container_depth == 0U || options.maximum_container_depth > kMediaCompatibilityDoctorMaximumContainerDepth) {
        return invalid("Maximum container depth must be between 1 and 16.");
    }
    if (options.target != MediaTargetPreset::broad_mp4 && options.target != MediaTargetPreset::webm) {
        return invalid("The selected media compatibility target is unsupported.");
    }
    return true;
}

} // namespace

double MediaRational::value() const noexcept {
    return denominator == 0U ? 0.0 : static_cast<double>(numerator) / static_cast<double>(denominator);
}

OperationResult<MediaCompatibilityReport> inspect_media_compatibility(std::string_view bytes,
                                                                       const MediaCompatibilityOptions& options,
                                                                       std::stop_token cancellation) {
    const auto validation = validate_options(options, bytes.size());
    if (std::holds_alternative<OperationError>(validation)) return std::get<OperationError>(validation);
    if (cancellation.stop_requested()) return cancelled();

    MediaCompatibilityReport report;
    report.input_bytes = bytes.size();
    if (bytes.empty()) {
        unsupported(report.container, "The empty input does not identify a supported media container.");
        unsupported(report.stream_inventory, "No media streams can be inspected in an empty input.");
        recommend(report, options.target);
        return report;
    }

    OperationResult<bool> parsed{false};
    if (bytes.size() >= 8U && fourcc(bytes, 4U, "ftyp")) {
        parsed = inspect_mp4(bytes, report, options, cancellation);
    } else if (bytes.size() >= 12U && fourcc(bytes, 0U, "RIFF") && fourcc(bytes, 8U, "AVI ")) {
        parsed = parse_avi(bytes, report, options, cancellation);
    } else if (bytes.size() >= 12U && fourcc(bytes, 0U, "RIFF") && fourcc(bytes, 8U, "WAVE")) {
        parsed = parse_wave(bytes, report, options, cancellation);
    } else if (is_matroska(bytes)) {
        parsed = parse_ebml(bytes, report, options, cancellation);
    } else if (is_mpeg_ts(bytes)) {
        report.container_kind = MediaContainerKind::mpeg_transport_stream;
        available(report.container, std::string("MPEG transport stream"));
        parsed = parse_mpeg_ts(bytes, report, options, cancellation);
    } else {
        unsupported(report.container, "The input signature does not identify a supported media container.");
        unsupported(report.stream_inventory, "No supported container parser matched the input.");
        parsed = true;
    }

    if (std::holds_alternative<OperationError>(parsed)) return std::get<OperationError>(parsed);
    if (cancellation.stop_requested()) return cancelled();
    if (report.recommendation.kind != MediaCorrectionKind::external_probe_required ||
        report.recommendation.explanation.empty()) {
        recommend(report, options.target);
    }
    return report;
}

std::string_view to_string(MediaContainerKind kind) noexcept {
    switch (kind) {
    case MediaContainerKind::unknown: return "unknown";
    case MediaContainerKind::iso_base_media: return "ISO Base Media";
    case MediaContainerKind::avi: return "AVI";
    case MediaContainerKind::wave: return "WAVE";
    case MediaContainerKind::matroska: return "Matroska";
    case MediaContainerKind::webm: return "WebM";
    case MediaContainerKind::mpeg_transport_stream: return "MPEG transport stream";
    }
    return "unknown";
}

std::string_view to_string(MediaStreamKind kind) noexcept {
    switch (kind) {
    case MediaStreamKind::unknown: return "unknown";
    case MediaStreamKind::video: return "video";
    case MediaStreamKind::audio: return "audio";
    case MediaStreamKind::subtitle: return "subtitle";
    case MediaStreamKind::data: return "data";
    }
    return "unknown";
}

std::string_view to_string(MediaFieldStatus status) noexcept {
    switch (status) {
    case MediaFieldStatus::available: return "available";
    case MediaFieldStatus::unavailable: return "unavailable";
    case MediaFieldStatus::unsupported: return "unsupported";
    case MediaFieldStatus::not_applicable: return "not_applicable";
    }
    return "unknown";
}

std::string_view to_string(MediaCorrectionKind kind) noexcept {
    switch (kind) {
    case MediaCorrectionKind::no_change: return "no_change";
    case MediaCorrectionKind::remux_container: return "remux_container";
    case MediaCorrectionKind::convert_selected_streams: return "convert_selected_streams";
    case MediaCorrectionKind::external_probe_required: return "external_probe_required";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
