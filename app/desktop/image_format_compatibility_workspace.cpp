// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "image_format_compatibility_workspace.h"

#include "nudglet/diagnostics/image_format_compatibility_doctor.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixdesc.h>
}

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

namespace compatibility = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kFindingsPerPage = 6U;
constexpr std::size_t kMaximumDetailBytes = 48U << 10U;

enum class Action { choose_and_inspect, cancel, previous_page, next_page };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<compatibility::ImageFormatCompatibilityReport> report;
    std::optional<nudglet::OperationError> error;
};

struct FormatProbe {
    compatibility::ImageFormatKind format;
    const char* decoder_name;
    const char* encoder_name;
};

constexpr std::array<FormatProbe, 6U> kProbes{{
    {compatibility::ImageFormatKind::jpeg, "mjpeg", "mjpeg"},
    {compatibility::ImageFormatKind::png, "png", "png"},
    {compatibility::ImageFormatKind::webp, "webp", "libwebp"},
    {compatibility::ImageFormatKind::tiff, "tiff", "tiff"},
    {compatibility::ImageFormatKind::gif, "gif", "gif"},
    {compatibility::ImageFormatKind::svg, "svg", ""},
}};

[[nodiscard]] std::string safe_display(std::string_view value) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 31U> hidden_sequences{{
        {"\xD8\x9C", "\\u061C"}, {"\xE1\xA0\x8E", "\\u180E"},
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x80\xA8", "\\u2028"}, {"\xE2\x80\xA9", "\\u2029"},
        {"\xE2\x81\xA0", "\\u2060"}, {"\xE2\x81\xA1", "\\u2061"},
        {"\xE2\x81\xA2", "\\u2062"}, {"\xE2\x81\xA3", "\\u2063"},
        {"\xE2\x81\xA4", "\\u2064"}, {"\xE2\x81\xA5", "\\u2065"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xE2\x81\xAA", "\\u206A"}, {"\xE2\x81\xAB", "\\u206B"},
        {"\xE2\x81\xAC", "\\u206C"}, {"\xE2\x81\xAD", "\\u206D"},
        {"\xE2\x81\xAE", "\\u206E"}, {"\xE2\x81\xAF", "\\u206F"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(std::min(value.size(), kMaximumDetailBytes));
    for (std::size_t offset = 0U; offset < value.size() && result.size() < kMaximumDetailBytes;) {
        bool hidden = false;
        for (const auto& [sequence, escaped] : hidden_sequences) {
            if (sequence.size() <= value.size() - offset &&
                value.substr(offset, sequence.size()) == sequence) {
                result.append(escaped);
                offset += sequence.size();
                hidden = true;
                break;
            }
        }
        if (hidden) continue;
        const auto byte = static_cast<unsigned char>(value[offset]);
        if (byte < 0x20U || byte == 0x7fU) {
            result.append("\\x");
            result.push_back(hex[byte >> 4U]);
            result.push_back(hex[byte & 0x0fU]);
            ++offset;
        } else if (value[offset] == '@') {
            // FLTK Browser interprets @ labels as formatting directives.
            result.append("\\x40");
            ++offset;
        } else {
            result.push_back(value[offset++]);
        }
    }
    if (result.size() >= kMaximumDetailBytes) {
        constexpr std::string_view marker = "\n[Display limit reached.]";
        result.resize(kMaximumDetailBytes - marker.size());
        result.append(marker);
    }
    return result;
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 34, label);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

void make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 20, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(11);
}

[[nodiscard]] std::optional<std::filesystem::path> choose_image_file(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a local image to inspect");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Images\t*.{jpg,jpeg,png,webp,tif,tiff,gif,svg,heic,heif,avif,JPG,JPEG,PNG,WEBP,TIF,TIFF,GIF,SVG,HEIC,HEIF,AVIF}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local image picker could not be opened.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the supported path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a local image file with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] bool is_remote_or_unclassified_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    if (root.empty()) return true;
    const UINT drive_type = GetDriveTypeW(root.c_str());
    return drive_type != DRIVE_FIXED && drive_type != DRIVE_REMOVABLE &&
           drive_type != DRIVE_CDROM && drive_type != DRIVE_RAMDISK;
#else
    // POSIX does not provide a portable way to classify a mounted filesystem as remote.
    (void)path;
    return false;
#endif
}

[[nodiscard]] nudglet::OperationError io_error(std::string message,
                                               nudglet::OperationErrorCode code = nudglet::OperationErrorCode::io_error) {
    return {code, std::move(message)};
}

#if defined(_WIN32)
class InputHandle final {
public:
    explicit InputHandle(HANDLE value) : value_(value) {}
    ~InputHandle() { if (value_ != INVALID_HANDLE_VALUE) CloseHandle(value_); }
    InputHandle(const InputHandle&) = delete;
    InputHandle& operator=(const InputHandle&) = delete;
    [[nodiscard]] HANDLE get() const noexcept { return value_; }
private:
    HANDLE value_{INVALID_HANDLE_VALUE};
};
#else
class InputHandle final {
public:
    explicit InputHandle(int value) : value_(value) {}
    ~InputHandle() { if (value_ >= 0) ::close(value_); }
    InputHandle(const InputHandle&) = delete;
    InputHandle& operator=(const InputHandle&) = delete;
    [[nodiscard]] int get() const noexcept { return value_; }
private:
    int value_{-1};
};

[[nodiscard]] int open_path_without_symlinks(const std::filesystem::path& path) {
#if !defined(O_NOFOLLOW) || !defined(O_DIRECTORY)
    (void)path;
    errno = ENOTSUP;
    return -1;
#else
    std::error_code path_error;
    const auto absolute = std::filesystem::absolute(path, path_error).lexically_normal();
    if (path_error || absolute.empty() || absolute.filename().empty()) {
        errno = EINVAL;
        return -1;
    }
    int directory = ::open(absolute.is_absolute() ? "/" : ".",
                           O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory < 0) return -1;
    const auto relative = absolute.is_absolute() ? absolute.relative_path() : absolute;
    for (auto component = relative.begin(); component != relative.end(); ++component) {
        const auto native = component->native();
        if (native.empty() || native == "." || native == "..") {
            ::close(directory);
            errno = EINVAL;
            return -1;
        }
        const auto next = std::next(component);
        if (next == relative.end()) {
            const int file = ::openat(directory, native.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            ::close(directory);
            return file;
        }
        const int child = ::openat(directory, native.c_str(),
                                   O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        ::close(directory);
        if (child < 0) return -1;
        directory = child;
    }
    ::close(directory);
    errno = EINVAL;
    return -1;
#endif
}
#endif

[[nodiscard]] std::variant<std::string, nudglet::OperationError> read_bounded_image(
    const std::filesystem::path& path, std::stop_token cancellation) {
    constexpr std::size_t maximum_bytes = compatibility::kImageFormatCompatibilityMaximumInputBytes;
    if (cancellation.stop_requested()) {
        return io_error("Image compatibility inspection was cancelled.", nudglet::OperationErrorCode::cancelled);
    }
    if (is_remote_or_unclassified_path(path)) {
        return io_error("This workspace does not open Windows network or unclassified drives.",
                        nudglet::OperationErrorCode::unsupported);
    }

    std::unique_ptr<InputHandle> input;
    std::uint64_t initial_size{};
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT |
                                    FILE_FLAG_SEQUENTIAL_SCAN,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        const auto code = error == ERROR_ACCESS_DENIED ? nudglet::OperationErrorCode::permission_denied
            : error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? nudglet::OperationErrorCode::not_found
                                                                             : nudglet::OperationErrorCode::io_error;
        return io_error("The selected image could not be opened as an ordinary local file.", code);
    }
    input = std::make_unique<InputHandle>(handle);
    FILE_ATTRIBUTE_TAG_INFO tag_info{};
    BY_HANDLE_FILE_INFORMATION before{};
    LARGE_INTEGER size{};
    if (GetFileType(handle) != FILE_TYPE_DISK ||
        GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag_info, sizeof(tag_info)) == 0 ||
        GetFileInformationByHandle(handle, &before) == 0 || GetFileSizeEx(handle, &size) == 0 ||
        (tag_info.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0U ||
        size.QuadPart <= 0) {
        return io_error("Choose a nonempty ordinary image file, not a link, directory, or special file.",
                        nudglet::OperationErrorCode::invalid_input);
    }
    initial_size = static_cast<std::uint64_t>(size.QuadPart);
#else
    const int descriptor = open_path_without_symlinks(path);
    if (descriptor < 0) {
        const int error = errno;
        const auto code = error == EACCES ? nudglet::OperationErrorCode::permission_denied
            : error == ENOENT ? nudglet::OperationErrorCode::not_found
            : error == ELOOP || error == EINVAL ? nudglet::OperationErrorCode::invalid_input
                                                : nudglet::OperationErrorCode::io_error;
        return io_error("The selected image could not be opened through ordinary local files and directories.", code);
    }
    input = std::make_unique<InputHandle>(descriptor);
    struct stat before {};
    if (::fstat(descriptor, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size <= 0) {
        return io_error("Choose a nonempty ordinary image file, not a link, directory, or special file.",
                        nudglet::OperationErrorCode::invalid_input);
    }
    initial_size = static_cast<std::uint64_t>(before.st_size);
#endif
    if (initial_size == 0U || initial_size > maximum_bytes ||
        initial_size > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
        return io_error("The image must be nonempty and no larger than 64 MiB.",
                        nudglet::OperationErrorCode::invalid_input);
    }

    std::string bytes;
    try {
        bytes.resize(static_cast<std::size_t>(initial_size));
    } catch (const std::exception&) {
        return io_error("Memory could not be reserved within the image input limit.",
                        nudglet::OperationErrorCode::internal_error);
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            return io_error("Image compatibility inspection was cancelled.",
                            nudglet::OperationErrorCode::cancelled);
        }
        const auto amount = std::min<std::size_t>(bytes.size() - offset, kReadChunkBytes);
#if defined(_WIN32)
        DWORD count = 0U;
        if (ReadFile(input->get(), bytes.data() + offset, static_cast<DWORD>(amount), &count, nullptr) == 0 ||
            count == 0U) {
            return io_error("The selected image changed or could not be read completely.");
        }
        offset += static_cast<std::size_t>(count);
#else
        const auto count = ::read(input->get(), bytes.data() + offset, amount);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return io_error("The selected image changed or could not be read completely.");
        offset += static_cast<std::size_t>(count);
#endif
    }
    if (cancellation.stop_requested()) {
        return io_error("Image compatibility inspection was cancelled.",
                        nudglet::OperationErrorCode::cancelled);
    }

#if defined(_WIN32)
    char trailing{};
    DWORD trailing_count = 0U;
    BY_HANDLE_FILE_INFORMATION after{};
    LARGE_INTEGER after_size{};
    const bool unchanged = ReadFile(input->get(), &trailing, 1U, &trailing_count, nullptr) != 0 &&
        trailing_count == 0U && GetFileInformationByHandle(input->get(), &after) != 0 &&
        GetFileSizeEx(input->get(), &after_size) != 0 &&
        after_size.QuadPart == static_cast<LONGLONG>(initial_size) &&
        before.dwVolumeSerialNumber == after.dwVolumeSerialNumber &&
        before.nFileIndexHigh == after.nFileIndexHigh && before.nFileIndexLow == after.nFileIndexLow &&
        before.ftLastWriteTime.dwHighDateTime == after.ftLastWriteTime.dwHighDateTime &&
        before.ftLastWriteTime.dwLowDateTime == after.ftLastWriteTime.dwLowDateTime;
#else
    char trailing{};
    ssize_t trailing_count = 0;
    do {
        trailing_count = ::read(input->get(), &trailing, 1U);
    } while (trailing_count < 0 && errno == EINTR);
    struct stat after {};
    bool unchanged = trailing_count == 0 && ::fstat(input->get(), &after) == 0 &&
        after.st_size == static_cast<off_t>(initial_size) && after.st_dev == before.st_dev &&
        after.st_ino == before.st_ino;
#if defined(__APPLE__)
    unchanged = unchanged && after.st_mtimespec.tv_sec == before.st_mtimespec.tv_sec &&
        after.st_mtimespec.tv_nsec == before.st_mtimespec.tv_nsec &&
        after.st_ctimespec.tv_sec == before.st_ctimespec.tv_sec &&
        after.st_ctimespec.tv_nsec == before.st_ctimespec.tv_nsec;
#else
    unchanged = unchanged && after.st_mtim.tv_sec == before.st_mtim.tv_sec &&
        after.st_mtim.tv_nsec == before.st_mtim.tv_nsec &&
        after.st_ctim.tv_sec == before.st_ctim.tv_sec &&
        after.st_ctim.tv_nsec == before.st_ctim.tv_nsec;
#endif
#endif
    if (!unchanged) return io_error("The selected image changed while it was being read.");
    return bytes;
}

void collect_codec_depths(const AVCodec* codec, std::vector<std::uint16_t>& depths,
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
        const auto* description = av_pix_fmt_desc_get(pixel_formats[index]);
        if (description == nullptr) continue;
        alpha = alpha || (description->flags & AV_PIX_FMT_FLAG_ALPHA) != 0U;
        for (std::size_t component = 0U; component < description->nb_components; ++component) {
            const int depth = description->comp[component].depth;
            if (depth <= 0 || depth > 64) continue;
            const auto value = static_cast<std::uint16_t>(depth);
            if (std::find(depths.begin(), depths.end(), value) == depths.end()) depths.push_back(value);
        }
    }
    std::sort(depths.begin(), depths.end());
    supports_alpha = alpha;
}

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

[[nodiscard]] compatibility::ImageFormatEngineAvailability query_iso_bmff_still_image_engine(
    compatibility::ImageFormatKind format) {
    compatibility::ImageFormatEngineAvailability engine;
    engine.format = format;
    engine.engine_name = "FFmpeg ISO BMFF still-image reader";
    engine.encoder = compatibility::ImageEngineStatus::unavailable;
    const AVInputFormat* demuxer = av_find_input_format("mov");
    const bool container_available = demuxer != nullptr &&
        has_comma_list_value(demuxer->name, "mov") &&
        (format == compatibility::ImageFormatKind::avif
             ? has_comma_list_value(demuxer->extensions, "avif")
             : (has_comma_list_value(demuxer->extensions, "heic") ||
                has_comma_list_value(demuxer->extensions, "heif")));
    bool codec_available = false;
    if (format == compatibility::ImageFormatKind::avif) {
        codec_available = avcodec_find_decoder(AV_CODEC_ID_AV1) != nullptr;
    } else {
        constexpr std::array candidate_codecs{AV_CODEC_ID_HEVC, AV_CODEC_ID_AV1,
                                              AV_CODEC_ID_VP9, AV_CODEC_ID_H264};
        codec_available = std::any_of(candidate_codecs.begin(), candidate_codecs.end(), [](AVCodecID codec) {
            return avcodec_find_decoder(codec) != nullptr;
        });
    }
    engine.decoder = container_available && codec_available
        ? compatibility::ImageEngineStatus::available : compatibility::ImageEngineStatus::unavailable;
    engine.decoder_preserves_color_profiles = false;
    engine.explanation = container_available && codec_available
        ? "FFmpeg exposes the matching still-image brand and at least one compatible codec. Actual first-frame decoding is attempted for this input; listed codecs do not prove every file is supported. No conversion or encoding is provided."
        : "The linked FFmpeg build is missing the matching HEIF/AVIF still-image demuxer extension or a compatible codec; payload pixels cannot be decoded here.";
    return engine;
}

[[nodiscard]] compatibility::ImageFormatEngineAvailability query_engine(const FormatProbe& probe) {
    compatibility::ImageFormatEngineAvailability engine;
    engine.format = probe.format;
    engine.engine_name = "FFmpeg runtime codec registry";
    engine.explanation = "Codec availability is queried from the installed FFmpeg runtime; it does not prove that Nudglet can convert or preserve image metadata.";
    const AVCodec* decoder = avcodec_find_decoder_by_name(probe.decoder_name);
    const AVCodec* encoder = probe.encoder_name[0] == '\0'
        ? nullptr : avcodec_find_encoder_by_name(probe.encoder_name);
    engine.decoder = decoder == nullptr ? compatibility::ImageEngineStatus::unavailable
                                        : compatibility::ImageEngineStatus::available;
    engine.encoder = encoder == nullptr ? compatibility::ImageEngineStatus::unavailable
                                        : compatibility::ImageEngineStatus::available;
    std::optional<bool> decoder_alpha;
    std::optional<bool> encoder_alpha;
    collect_codec_depths(decoder, engine.decoder_supported_bit_depths, decoder_alpha);
    collect_codec_depths(encoder, engine.encoder_supported_bit_depths, encoder_alpha);
    // Pixel codec registry entries do not indicate profile metadata retention. Nudglet's current
    // image decoder/encoder pixel interfaces pass pixels without embedded ICC metadata.
    engine.decoder_preserves_color_profiles = false;
    engine.encoder_preserves_color_profiles = false;
    engine.decoder_preserves_transparency = decoder_alpha;
    engine.encoder_preserves_transparency = encoder_alpha;
    return engine;
}

[[nodiscard]] compatibility::ImageFormatCompatibilityOptions make_options() {
    compatibility::ImageFormatCompatibilityOptions options;
    options.engines.reserve(kProbes.size() + 2U);
    for (const auto& probe : kProbes) options.engines.push_back(query_engine(probe));
    options.engines.push_back(query_iso_bmff_still_image_engine(compatibility::ImageFormatKind::heif));
    options.engines.push_back(query_iso_bmff_still_image_engine(compatibility::ImageFormatKind::avif));
    return options;
}

[[nodiscard]] std::string optional_bool_text(const std::optional<bool>& value,
                                             std::string_view yes,
                                             std::string_view no,
                                             std::string_view unknown) {
    if (!value) return std::string(unknown);
    return std::string(*value ? yes : no);
}

[[nodiscard]] std::string depth_list_text(const std::vector<std::uint16_t>& depths) {
    if (depths.empty()) return "not reported by runtime";
    std::ostringstream output;
    for (std::size_t index = 0U; index < depths.size(); ++index) {
        if (index != 0U) output << ", ";
        output << depths[index];
    }
    output << " bits per component";
    return output.str();
}

[[nodiscard]] std::string report_summary(const compatibility::ImageFormatCompatibilityReport& report) {
    std::ostringstream output;
    const bool primary_item = report.container == compatibility::ImageFormatKind::heif ||
                              report.container == compatibility::ImageFormatKind::avif;
    output << "Container: " << compatibility::to_string(report.container) << '\n';
    output << (primary_item ? "Primary item dimensions: " : "Dimensions: ");
    if (report.width && report.height) output << *report.width << " × " << *report.height << " px";
    else output << "not reported";
    output << (primary_item ? "\nPrimary item uniform channel depth: " : "\nBits per sample: ");
    if (report.bit_depth) output << *report.bit_depth;
    else if (primary_item) output << "not reported by the supported property scan (missing, nonuniform, or unsupported)";
    else output << "not reported";
    output << "\nFormat supports embedded color profiles: "
           << (report.format_supports_embedded_color_profiles ? "yes" : "no");
    output << "\nEmbedded profile: "
           << optional_bool_text(report.embedded_color_profile_present,
                                 "detected in inspected metadata", "not detected in inspected metadata", "unknown");
    if (primary_item) {
        if (report.embedded_color_profile_present == true) {
            output << "\nICC profile fact: detected through a primary-item prof/rICC property; profile bytes and conformance were not validated.";
        } else if (report.embedded_color_profile_present == false) {
            output << "\nICC profile fact: not detected in inspected primary-item properties.";
        } else {
            output << "\nICC profile fact: unknown because the supported scan could not classify the color property.";
        }
    }
    output << "\nFormat supports transparency: " << (report.format_supports_transparency ? "yes" : "no");
    if (primary_item) {
        output << "\nAlpha-channel evidence: ";
        if (report.transparency_present == true) {
            output << "explicitly identified in primary-item pixi channel descriptors; pixel opacity was not inspected.";
        } else {
            output << "not established by the supported scan; nclx color information does not establish alpha.";
        }
    } else {
        output << "\nTransparency feature: "
               << optional_bool_text(report.transparency_present,
                                     "present (not a per-pixel opacity test)",
                                     "not detected in inspected metadata", "unknown");
    }
    output << "\nMetadata scan: " << (report.metadata_scan_complete
        ? "complete within the supported header/metadata scope" : "limited or incomplete");
    output << "\nPayload decode: " << compatibility::to_string(report.payload_decode_status);
    if (report.decoded_dimensions_match) {
        output << " | parser and decoded dimensions " << (*report.decoded_dimensions_match ? "match" : "differ");
    }
    if (report.payload_decoded) {
        output << "\nOnly the first frame was decoded; additional animation frames or TIFF pages were not checked.";
    } else {
        output << "\nPixel payload was not decoded or validated.";
    }
    output << "\nChunks or structures examined: " << report.chunks_examined;
    output << "\n\nRuntime codec status: ";
    output << (report.engine.engine_name.empty() ? "not supplied" : report.engine.engine_name) << '\n';
    output << "Decoder: " << compatibility::to_string(report.engine.decoder)
           << " | encoder: " << compatibility::to_string(report.engine.encoder) << '\n';
    output << "Decoder depths: " << depth_list_text(report.engine.decoder_supported_bit_depths) << '\n';
    output << "Encoder depths: " << depth_list_text(report.engine.encoder_supported_bit_depths) << '\n';
    output << "Profile retention: decoder "
           << optional_bool_text(report.engine.decoder_preserves_color_profiles, "yes", "no", "unknown")
           << " | encoder "
           << optional_bool_text(report.engine.encoder_preserves_color_profiles, "yes", "no", "unknown") << '\n';
    output << "Transparency retention: decoder "
           << optional_bool_text(report.engine.decoder_preserves_transparency, "yes", "no", "unknown")
           << " | encoder "
           << optional_bool_text(report.engine.encoder_preserves_transparency, "yes", "no", "unknown");
    if (report.container == compatibility::ImageFormatKind::heif ||
        report.container == compatibility::ImageFormatKind::avif) {
        output << "\nOptional image-payload decoder: " << compatibility::to_string(report.engine.decoder)
               << "; first-frame pixel decoding is attempted only when FFmpeg reports the matching still-image brand and a compatible codec."
               << " The reported decode result applies to this file, and no conversion or encoding is provided.";
        if (!report.engine.explanation.empty()) output << "\n" << report.engine.explanation;
    } else if (!report.engine.explanation.empty()) {
        output << "\n" << report.engine.explanation;
    }
    output << "\nICC profile contents and color-space conformance are not parsed; profile rows describe metadata presence and the runtime pixel-codec interface only.";
    output << "\n\nPixel decoding validates only the first supported frame and does not claim that conversion succeeds. No file is written.";
    return output.str();
}

[[nodiscard]] std::string finding_summary(const compatibility::ImageCompatibilityFinding& finding) {
    return "[" + std::string(compatibility::to_string(finding.severity)) + "] " + finding.message;
}

[[nodiscard]] std::string finding_detail(const compatibility::ImageCompatibilityFinding& finding,
                                          const compatibility::ImageFormatCompatibilityReport& report) {
    std::ostringstream output;
    output << "Finding: " << compatibility::to_string(finding.code) << "\n";
    output << "Severity: " << compatibility::to_string(finding.severity) << "\n\n";
    output << finding.message << "\n\n";
    output << "Context: " << compatibility::to_string(report.container) << " metadata; "
           << report.input_bytes << " input bytes; "
           << (report.metadata_scan_complete ? "the supported metadata scan completed" : "metadata scan coverage is limited")
           << ". First-frame decode: " << compatibility::to_string(report.payload_decode_status) << '.';
    return output.str();
}

[[nodiscard]] std::string safe_error(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The selected file is empty, exceeds 64 MiB, or is outside supported image limits.";
    case nudglet::OperationErrorCode::not_found:
        return "The selected image is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "Access to the selected image was denied.";
    case nudglet::OperationErrorCode::io_error:
        return "The selected image could not be opened or read consistently.";
    case nudglet::OperationErrorCode::cancelled:
        return "Image compatibility inspection was cancelled. No partial report is shown.";
    case nudglet::OperationErrorCode::unsupported:
        return "This workspace cannot open the selected network or unclassified Windows drive.";
    case nudglet::OperationErrorCode::internal_error:
        return "Image compatibility inspection stopped after an internal processing error.";
    }
    return "Image compatibility inspection did not complete.";
}

} // namespace

compatibility::ImageFormatCompatibilityOptions
make_image_format_compatibility_workspace_options() {
    return make_options();
}

std::string format_image_format_compatibility_workspace_summary(
    const compatibility::ImageFormatCompatibilityReport& report) {
    return safe_display(report_summary(report));
}

class ImageFormatCompatibilityWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_page(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        parent_tabs_->remove(page_);
        delete page_;
    }

private:
    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_scheduled_ = false;
        self->poll_completion();
        if (self->busy_) self->schedule_poll();
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    static void finding_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->render_selected_finding();
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void schedule_poll() {
        if (!poll_scheduled_) {
            Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
            poll_scheduled_ = true;
        }
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 22;
        const int full = std::max(120, width - 44);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Image Format Compatibility");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 27, full, 55,
            "Inspect bounded image-container metadata and the installed FFmpeg codec registry. HEIF/AVIF primary-item properties are reported within supported scope. The report scans at most 64 MiB and 100,000 structures (SVG declarations up to 1 MiB) and does not promise that conversion will work.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        choose_button_ = make_button(left, y + 91, 218, "Choose image and inspect", true);
        cancel_button_ = make_button(left + 230, y + 91, 104, "Cancel");
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 348, y + 91, std::max(100, full - 348), 36,
                             "Choose a local image. Its name and path will not be displayed.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        make_caption(left, y + 137, full, "Container, metadata, and runtime engine");
        summary_ = new Fl_Multiline_Output(left, y + 158, full, 220);
        summary_->readonly(1);
        summary_->wrap(1);
        summary_->textsize(12);
        summary_->value("Supported headers include JPEG, PNG, WebP, TIFF, GIF, SVG, HEIF/HEIC, and AVIF. Raster payloads receive bounded first-frame decoding when the linked FFmpeg build supports their container and codec. HEIF/AVIF payload decoding requires the matching still-image brand support and a compatible codec. SVG declarations are reported as metadata; SVG is never evaluated.");

        const int content_y = y + 410;
        const int footer_y = y + height - 56;
        const int content_height = std::max(90, footer_y - content_y - 12);
        const int list_width = std::max(250, full / 3);
        make_caption(left, content_y - 22, list_width, "Compatibility findings");
        findings_browser_ = new Fl_Browser(left, content_y, list_width, content_height);
        findings_browser_->type(FL_HOLD_BROWSER);
        findings_browser_->textsize(12);
        findings_browser_->callback(finding_callback, this);
        make_caption(left + list_width + 16, content_y - 22,
                     std::max(90, full - list_width - 16), "Finding details and scope");
        detail_ = new Fl_Multiline_Output(left + list_width + 16, content_y,
                                          std::max(90, full - list_width - 16), content_height);
        detail_->readonly(1);
        detail_->wrap(1);
        detail_->textsize(12);
        detail_->value("No finding selected. The scan inspects container metadata only, within bounded parser limits. It does not decode pixels, assess visual transparency per pixel, evaluate SVG, or write files.");

        previous_button_ = make_button(left, footer_y, 118, "Previous findings");
        next_button_ = make_button(left + 128, footer_y, 118, "Next findings");
        previous_button_->deactivate();
        next_button_->deactivate();
        page_status_ = new Fl_Box(left + 258, footer_y, std::max(100, full - 258), 34,
                                  "No findings to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(12);

        bind(choose_button_, Action::choose_and_inspect, 0U);
        bind(cancel_button_, Action::cancel, 1U);
        bind(previous_button_, Action::previous_page, 2U);
        bind(next_button_, Action::next_page, 3U);
        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view value) {
        const auto text = safe_display(value);
        status_->copy_label(text.c_str());
    }

    void set_detail(std::string_view value) {
        const auto text = safe_display(value);
        detail_->value(text.c_str());
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            choose_button_->deactivate();
            findings_browser_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
            cancel_button_->activate();
            schedule_poll();
        } else {
            choose_button_->activate();
            findings_browser_->activate();
            cancel_button_->deactivate();
            update_page_controls();
        }
    }

    void choose_and_inspect() {
        if (busy_) return;
        std::string error;
        const auto selected = choose_image_file(error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!selected) return;
        start_inspection(*selected);
    }

    void start_inspection(const std::filesystem::path& path) {
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        report_.reset();
        page_index_ = 0U;
        findings_browser_->clear();
        summary_->value("Reading the selected image, inspecting bounded container metadata, and checking one raster frame where supported. No file writes will occur.");
        set_detail("Inspection in progress. The selected file name and path are hidden.");
        set_busy(true);
        set_status("Inspecting the selected image locally; source bytes are not changed.");
        try {
            worker_ = std::jthread([this, path, token](std::stop_token thread_stop) {
                Completion completion;
                try {
                    auto read = read_bounded_image(path, token);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&read)) {
                        completion.error = *failure;
                    } else if (thread_stop.stop_requested() || token.stop_requested()) {
                        completion.error = io_error("Image compatibility inspection was cancelled.",
                                                    nudglet::OperationErrorCode::cancelled);
                    } else {
                        auto options = make_image_format_compatibility_workspace_options();
                        options.decode_payload = true;
                        const auto inspected = compatibility::inspect_image_format_compatibility(
                            std::get<std::string>(read), options, token);
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&inspected)) {
                            completion.error = *failure;
                        } else {
                            completion.report = std::get<compatibility::ImageFormatCompatibilityReport>(inspected);
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = io_error("Image compatibility inspection stopped after an internal processing error.",
                                                nudglet::OperationErrorCode::internal_error);
                } catch (...) {
                    completion.error = io_error("Image compatibility inspection stopped after an internal processing error.",
                                                nudglet::OperationErrorCode::internal_error);
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = io_error("Image compatibility inspection was cancelled.",
                                                nudglet::OperationErrorCode::cancelled);
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local inspection worker could not be started.");
            summary_->value("No report was produced because the local inspection worker could not be started.");
            set_detail("No image data was changed.");
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_and_inspect:
            choose_and_inspect();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. No file is written.");
            }
            break;
        case Action::previous_page:
            if (!busy_ && page_index_ > 0U) {
                --page_index_;
                render_findings();
            }
            break;
        case Action::next_page:
            if (!busy_ && report_ && (page_index_ + 1U) * kFindingsPerPage < report_->findings.size()) {
                ++page_index_;
                render_findings();
            }
            break;
        }
    }

    void poll_completion() {
        std::optional<Completion> completion;
        {
            std::lock_guard lock(result_mutex_);
            if (completion_) {
                completion = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completion) return;
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completion->error) {
            set_status(safe_error(completion->error->code));
            summary_->value("No compatibility report was produced. The selected source image remains unchanged.");
            set_detail("Inspection stopped. Choose an ordinary local image file and try again. The workspace does not display selected paths or names.");
            return;
        }
        report_ = std::move(completion->report);
        if (!report_) {
            set_status("Inspection finished without a report.");
            return;
        }
        const auto summary = format_image_format_compatibility_workspace_summary(*report_);
        summary_->value(summary.c_str());
        set_status("Inspection complete. Metadata and any reported first-frame decode are shown; no files changed.");
        page_index_ = 0U;
        render_findings();
    }

    void render_findings() {
        findings_browser_->clear();
        if (!report_) {
            page_status_->copy_label("No findings to review.");
            previous_button_->deactivate();
            next_button_->deactivate();
            return;
        }
        const auto first = page_index_ * kFindingsPerPage;
        const auto end = std::min(report_->findings.size(), first + kFindingsPerPage);
        for (std::size_t index = first; index < end; ++index) {
            const auto text = safe_display(finding_summary(report_->findings[index]));
            findings_browser_->add(text.c_str());
        }
        if (end > first) findings_browser_->value(1);
        render_selected_finding();
        update_page_controls();
    }

    void render_selected_finding() {
        if (!report_) {
            set_detail("No finding selected.");
            return;
        }
        const int selected = findings_browser_->value();
        const auto first = page_index_ * kFindingsPerPage;
        if (selected <= 0 || first + static_cast<std::size_t>(selected) > report_->findings.size()) {
            set_detail("No findings were emitted by the configured checks. This does not prove complete file compatibility. The compressed payload was not decoded.");
            return;
        }
        const auto index = first + static_cast<std::size_t>(selected - 1);
        set_detail(finding_detail(report_->findings[index], *report_));
    }

    void update_page_controls() {
        if (!report_ || report_->findings.empty()) {
            previous_button_->deactivate();
            next_button_->deactivate();
            page_status_->copy_label("No findings were emitted by this bounded scan.");
            return;
        }
        const auto pages = (report_->findings.size() + kFindingsPerPage - 1U) / kFindingsPerPage;
        std::ostringstream label;
        label << "Findings " << page_index_ + 1U << " of " << pages << " | "
              << report_->findings.size() << " total";
        const auto text = safe_display(label.str());
        page_status_->copy_label(text.c_str());
        if (busy_ || page_index_ == 0U) previous_button_->deactivate();
        else previous_button_->activate();
        if (busy_ || page_index_ + 1U >= pages) next_button_->deactivate();
        else next_button_->activate();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Box* status_{};
    Fl_Multiline_Output* summary_{};
    Fl_Browser* findings_browser_{};
    Fl_Multiline_Output* detail_{};
    Fl_Box* page_status_{};
    std::array<ActionContext, 4U> contexts_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    std::optional<compatibility::ImageFormatCompatibilityReport> report_;
    std::size_t page_index_{};
    bool busy_{};
    bool poll_scheduled_{};
};

ImageFormatCompatibilityWorkspace::ImageFormatCompatibilityWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

ImageFormatCompatibilityWorkspace::~ImageFormatCompatibilityWorkspace() = default;

} // namespace nudglet::desktop
