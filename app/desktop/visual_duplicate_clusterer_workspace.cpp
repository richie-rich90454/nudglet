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

#include "visual_duplicate_clusterer_workspace.h"

#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/visual_duplicate_clusterer.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_RGB_Image.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iomanip>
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

namespace nudglet::desktop {
namespace {

namespace visual = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumSelectedImages = 250U;
constexpr std::size_t kMaximumCompressedInputBytes = 256U << 20U;
constexpr std::size_t kMaximumPixelsPerImage = 8'000'000U;
constexpr std::size_t kMaximumTotalPixels = 32'000'000U;
constexpr std::size_t kMaximumRenderedBytes = 512U << 10U;
constexpr std::size_t kMaximumCandidatePairs = 20'000U;

enum class Action {
    choose_files,
    clear_files,
    analyze,
    cancel,
    settings_changed,
    cluster_selected,
    pair_selected,
    image_selected
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct RunResult {
    std::vector<visual::DecodedRasterImage> decoded_images;
    visual::VisualDuplicateReport report;
};

struct Completion {
    std::optional<RunResult> result;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] std::string path_utf8(const std::filesystem::path& path) {
    const auto encoded = path.generic_u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] std::size_t utf8_sequence_length(std::string_view text, std::size_t offset) noexcept {
    if (offset >= text.size()) return 0U;
    const auto lead = static_cast<unsigned char>(text[offset]);
    if (lead <= 0x7fU) return 1U;
    std::size_t length{};
    if (lead >= 0xc2U && lead <= 0xdfU) length = 2U;
    else if (lead >= 0xe0U && lead <= 0xefU) length = 3U;
    else if (lead >= 0xf0U && lead <= 0xf4U) length = 4U;
    else return 0U;
    if (length > text.size() - offset) return 0U;
    for (std::size_t index = 1U; index < length; ++index) {
        if ((static_cast<unsigned char>(text[offset + index]) & 0xc0U) != 0x80U) return 0U;
    }
    const auto second = static_cast<unsigned char>(text[offset + 1U]);
    if ((lead == 0xe0U && second < 0xa0U) || (lead == 0xedU && second >= 0xa0U) ||
        (lead == 0xf0U && second < 0x90U) || (lead == 0xf4U && second > 0x8fU)) return 0U;
    return length;
}

[[nodiscard]] std::string safe_display(std::string_view value, std::size_t maximum_bytes = 16U << 10U,
                                       bool preserve_line_breaks = false) {
    static constexpr char hex[] = "0123456789ABCDEF";
    struct HiddenSequence { std::string_view encoded; std::string_view escaped; };
    static constexpr std::array<HiddenSequence, 16U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xEF\xBB\xBF", "\\uFEFF"}, {"\xC2\xAD", "\\u00AD"},
    }};
    std::string output;
    output.reserve(std::min(value.size(), maximum_bytes));
    bool clipped = false;
    for (std::size_t offset = 0U; offset < value.size();) {
        bool escaped_hidden = false;
        for (const auto& sequence : hidden) {
            if (offset + sequence.encoded.size() <= value.size() &&
                value.substr(offset, sequence.encoded.size()) == sequence.encoded) {
                if (output.size() + sequence.escaped.size() > maximum_bytes) {
                    clipped = true;
                    break;
                }
                output.append(sequence.escaped);
                offset += sequence.encoded.size();
                escaped_hidden = true;
                break;
            }
        }
        if (clipped) break;
        if (escaped_hidden) continue;
        const auto byte = static_cast<unsigned char>(value[offset]);
        const auto length = utf8_sequence_length(value, offset);
        const bool allowed_layout = preserve_line_breaks && (byte == '\n' || byte == '\t');
        const bool control = length == 1U && ((byte < 0x20U && !allowed_layout) || byte == 0x7fU);
        if (length == 0U || control) {
            if (output.size() + 4U > maximum_bytes) {
                clipped = true;
                break;
            }
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0fU]);
            ++offset;
            continue;
        }
        if (output.size() + length > maximum_bytes) {
            clipped = true;
            break;
        }
        output.append(value.substr(offset, length));
        offset += length;
    }
    if (clipped) output.append("… [path shortened]");
    return output;
}

[[nodiscard]] bool windows_path_is_remote_or_unknown(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    if (root.empty()) return true;
    const auto type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM && type != DRIVE_RAMDISK;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool parse_integer(const Fl_Input& input, std::size_t minimum,
                                 std::size_t maximum, std::size_t& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::size_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed < minimum || parsed > maximum) {
        return false;
    }
    value = parsed;
    return true;
}

void append_bounded(std::string& output, std::string_view value) {
    if (output.size() >= kMaximumRenderedBytes) return;
    auto count = std::min(value.size(), kMaximumRenderedBytes - output.size());
    if (count < value.size()) {
        while (count > 0U && count < value.size() &&
               (static_cast<unsigned char>(value[count]) & 0xc0U) == 0x80U) {
            --count;
        }
    }
    output.append(value.substr(0U, count));
}

[[nodiscard]] std::string image_label(const visual::VisualDuplicateImageRecord& image,
                                      const std::filesystem::path& path,
                                      std::size_t index) {
    std::ostringstream text;
    text << "Image " << index + 1U << "  " << safe_display(path_utf8(path.filename()), 180U)
         << "  " << image.width << '×' << image.height;
    if (image.low_detail) text << "  [low detail; matches remain uncertain]";
    return text.str();
}

[[nodiscard]] std::string pair_label(const visual::VisualDuplicatePair& pair,
                                     const std::vector<std::filesystem::path>& paths,
                                     std::size_t index) {
    std::ostringstream text;
    text << "Pair " << index + 1U << "  [" << visual::to_string(pair.classification) << "]  Hamming "
         << static_cast<unsigned>(pair.hamming_distance) << "/64  score " << std::fixed << std::setprecision(3)
         << pair.perceptual_similarity_score;
    if (pair.left_image_index < paths.size() && pair.right_image_index < paths.size()) {
        text << "  " << safe_display(path_utf8(paths[pair.left_image_index].filename()), 80U)
             << " ↔ " << safe_display(path_utf8(paths[pair.right_image_index].filename()), 80U);
    }
    return text.str();
}

[[nodiscard]] std::string fingerprint_hex(std::uint64_t value) {
    std::ostringstream text;
    text << std::hex << std::setw(16) << std::setfill('0') << value;
    return text.str();
}

[[nodiscard]] std::optional<nudglet::OperationError> validate_input_path(
    const std::filesystem::path& path, std::size_t& compressed_bytes) {
    if (windows_path_is_remote_or_unknown(path)) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Windows network, unknown, and non-local drive locations are not accepted.");
    }
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Every selected image must be an ordinary, non-symlink file.");
    }
    const auto bytes = std::filesystem::file_size(path, error);
    if (error || bytes == 0U || bytes > visual::kRasterImageDecoderMaximumInputBytes) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Each image must be non-empty and no larger than the decoder's 64 MiB input limit.");
    }
    if (bytes > kMaximumCompressedInputBytes - compressed_bytes) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The selected images exceed the 256 MiB combined compressed-input limit.");
    }
    compressed_bytes += static_cast<std::size_t>(bytes);
    return std::nullopt;
}

[[nodiscard]] Completion decode_and_cluster(const std::vector<std::filesystem::path>& paths,
                                            visual::VisualDuplicateOptions options,
                                            std::stop_token cancellation) {
    Completion completion;
    RunResult run;
    run.decoded_images.reserve(paths.size());
    std::size_t compressed_bytes = 0U;
    std::size_t total_pixels = 0U;

    visual::RasterImageDecodeOptions decode_options;
    decode_options.maximum_pixels = kMaximumPixelsPerImage;
    decode_options.maximum_dimension = visual::kRasterImageDecoderMaximumDimension;
    decode_options.maximum_output_bytes = kMaximumPixelsPerImage * 3U;
    decode_options.preserve_alpha = false;

    for (const auto& path : paths) {
        if (cancellation.stop_requested()) {
            completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                          "Visual duplicate analysis was cancelled. No partial results are shown.");
            return completion;
        }
        if (auto invalid = validate_input_path(path, compressed_bytes); invalid.has_value()) {
            completion.error = std::move(*invalid);
            return completion;
        }
        auto decoded = visual::decode_raster_image_file(path, decode_options, cancellation);
        if (const auto* error = std::get_if<nudglet::OperationError>(&decoded)) {
            completion.error = *error;
            return completion;
        }
        auto image = std::get<visual::DecodedRasterImage>(std::move(decoded));
        if (image.height != 0U && static_cast<std::size_t>(image.width) >
                std::numeric_limits<std::size_t>::max() / image.height) {
            completion.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                          "A decoded image dimension exceeds the bounded pixel counter.");
            return completion;
        }
        const auto pixels = static_cast<std::size_t>(image.width) * image.height;
        if (pixels > kMaximumTotalPixels - total_pixels) {
            completion.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                          "Decoded images exceed the 32-megapixel combined workspace limit.");
            return completion;
        }
        total_pixels += pixels;
        run.decoded_images.push_back(std::move(image));
    }

    std::vector<std::string> references;
    references.reserve(paths.size());
    for (std::size_t index = 0U; index < paths.size(); ++index) {
        references.push_back("image-" + std::to_string(index + 1U));
    }
    std::vector<visual::VisualDuplicateRaster> rasters;
    rasters.reserve(run.decoded_images.size());
    for (std::size_t index = 0U; index < run.decoded_images.size(); ++index) {
        const auto& image = run.decoded_images[index];
        rasters.push_back({references[index], image.rgb24, image.width, image.height, image.row_stride});
    }

    auto clustered = visual::cluster_visual_duplicates(rasters, options, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&clustered)) {
        completion.error = *error;
        return completion;
    }
    if (cancellation.stop_requested()) {
        completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                      "Visual duplicate analysis was cancelled. No partial results are shown.");
        return completion;
    }
    run.report = std::get<visual::VisualDuplicateReport>(std::move(clustered));
    completion.result = std::move(run);
    return completion;
}

} // namespace

class VisualDuplicateClustererWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_page(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        clear_pair_images();
        if (page_ != nullptr) {
            if (page_->parent() != nullptr) page_->parent()->remove(page_);
            delete page_;
        }
    }

private:
    static void widget_callback(Fl_Widget*, void* raw) {
        auto* context = static_cast<ActionContext*>(raw);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->perform(context->action);
        }
    }

    void bind(Fl_Widget* widget, Action action) {
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        widget->callback(widget_callback, context.get());
        contexts_.push_back(std::move(context));
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action,
                          bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 32, label);
        button->labelsize(12);
        if (primary) button->labelfont(FL_HELVETICA_BOLD);
        bind(button, action);
        return button;
    }

    Fl_Multiline_Output* add_output(int x, int y, int width, int height) {
        auto* output = new Fl_Multiline_Output(x, y, width, height);
        output->textsize(11);
        output->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        return output;
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = std::max(parent_tabs_->w(), 360);
        const int height = std::max(parent_tabs_->h(), 520);
        const int left = x + 14;
        const int full = width - 28;

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Visual Duplicate Clusterer");
        page_->begin();
        auto* title = new Fl_Box(left, y + 7, full, 27, "Visual Duplicate Clusterer");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(17);
        auto* description = new Fl_Box(
            left, y + 35, full, 38,
            "Find bounded perceptual-similarity candidates across selected local images. Review clusters and uncertain pairs; a match is not proof of identical pixels.");
        description->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        description->labelsize(11);

        choose_button_ = add_button(left, y + 77, 150, "Choose images…", Action::choose_files);
        clear_button_ = add_button(left + 158, y + 77, 112, "Clear selection", Action::clear_files);
        analyze_button_ = add_button(left + 278, y + 77, 130, "Find candidates", Action::analyze, true);
        cancel_button_ = add_button(left + 416, y + 77, 80, "Cancel", Action::cancel);
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 506, y + 77, std::max(80, full - 506), 32,
                             "Select at least two image files.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        auto* options_caption = new Fl_Box(left, y + 112, 60, 25, "Settings:");
        options_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        options_caption->labelfont(FL_HELVETICA_BOLD);
        auto* likely_label = new Fl_Box(left + 64, y + 112, 122, 25, "Likely Hamming distance");
        likely_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        likely_distance_ = new Fl_Input(left + 190, y + 112, 40, 25);
        likely_distance_->maximum_size(2);
        likely_distance_->value("10");
        auto* margin_label = new Fl_Box(left + 240, y + 112, 132, 25, "Uncertainty margin");
        margin_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        uncertainty_margin_ = new Fl_Input(left + 374, y + 112, 40, 25);
        uncertainty_margin_->maximum_size(2);
        uncertainty_margin_->value("4");
        auto* comparisons_label = new Fl_Box(left + 424, y + 112, 142, 25, "Pair comparison budget");
        comparisons_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        pair_budget_ = new Fl_Input(left + 570, y + 112, 78, 25);
        pair_budget_->maximum_size(6);
        pair_budget_->value("50000");
        bind(likely_distance_, Action::settings_changed);
        bind(uncertainty_margin_, Action::settings_changed);
        bind(pair_budget_, Action::settings_changed);

        selection_ = add_output(left, y + 143, full, 66);
        selection_->value("No image files selected. Choose files explicitly; folders are not traversed.");
        summary_ = new Fl_Box(left, y + 213, full, 50, "No analysis report yet.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(11);

        const int tabs_y = y + 267;
        const int tabs_height = std::max(190, height - 279);
        views_ = new Fl_Tabs(left, tabs_y, full, tabs_height);
        views_->begin();

        clusters_page_ = new Fl_Group(left, tabs_y + 24, full, tabs_height - 24, "Likely clusters");
        clusters_page_->begin();
        const int body_y = tabs_y + 30;
        const int body_height = tabs_height - 38;
        const int left_width = std::max(200, full * 32 / 100);
        cluster_list_ = new Fl_Browser(left, body_y, left_width, body_height);
        cluster_list_->textsize(10);
        cluster_list_->when(FL_WHEN_CHANGED);
        bind(cluster_list_, Action::cluster_selected);
        cluster_detail_ = add_output(left + left_width + 10, body_y,
                                     std::max(160, full - left_width - 10), body_height);
        cluster_detail_->value("Likely-match clusters are connected components formed only from likely-match links. Select a cluster to review its images and candidate-pair indexes.");
        clusters_page_->end();

        pairs_page_ = new Fl_Group(left, tabs_y + 24, full, tabs_height - 24, "Candidate pairs");
        pairs_page_->begin();
        pair_list_ = new Fl_Browser(left, body_y, left_width, body_height);
        pair_list_->textsize(10);
        pair_list_->when(FL_WHEN_CHANGED);
        bind(pair_list_, Action::pair_selected);
        const int review_x = left + left_width + 10;
        const int review_width = std::max(160, full - left_width - 10);
        pair_detail_ = add_output(review_x, body_y, review_width, std::max(96, body_height * 38 / 100));
        pair_detail_->value("Select a candidate pair to review its confidence class, Hamming distance, normalized score, transformations, and source previews.");
        const int image_y = body_y + std::max(96, body_height * 38 / 100) + 24;
        const int image_height = std::max(70, body_height - (image_y - body_y) - 22);
        const int image_width = std::max(70, (review_width - 10) / 2);
        left_image_caption_ = new Fl_Box(review_x, image_y - 21, image_width, 18, "Image A");
        left_image_caption_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        right_image_caption_ = new Fl_Box(review_x + image_width + 10, image_y - 21,
                                          image_width, 18, "Image B");
        right_image_caption_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        left_image_box_ = new Fl_Box(review_x, image_y, image_width, image_height);
        right_image_box_ = new Fl_Box(review_x + image_width + 10, image_y, image_width, image_height);
        left_image_box_->box(FL_DOWN_BOX);
        right_image_box_->box(FL_DOWN_BOX);
        pairs_page_->end();

        inventory_page_ = new Fl_Group(left, tabs_y + 24, full, tabs_height - 24, "Image inventory");
        inventory_page_->begin();
        image_list_ = new Fl_Browser(left, body_y, left_width, body_height);
        image_list_->textsize(10);
        image_list_->when(FL_WHEN_CHANGED);
        bind(image_list_, Action::image_selected);
        image_detail_ = add_output(left + left_width + 10, body_y,
                                   std::max(160, full - left_width - 10), body_height);
        image_detail_->value("The inventory reports decoded dimensions, detail level, and all deterministic fingerprint variants.");
        inventory_page_->end();

        views_->end();
        page_->end();
        parent_tabs_->end();
        render_selection();
    }

    static void poll_callback(void* raw) {
        auto* self = static_cast<Impl*>(raw);
        if (self == nullptr) return;
        self->poll_scheduled_ = false;
        self->poll_completion();
        if (self->busy_) self->schedule_poll();
    }

    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void set_status(std::string_view text) {
        const auto display = safe_display(text, 900U);
        status_->copy_label(display.c_str());
        status_->redraw();
    }

    void render_selection() {
        std::string text;
        for (std::size_t index = 0U; index < paths_.size(); ++index) {
            append_bounded(text, std::to_string(index + 1U));
            append_bounded(text, ". ");
            append_bounded(text, safe_display(path_utf8(paths_[index])));
            append_bounded(text, "\n");
            if (text.size() >= kMaximumRenderedBytes) break;
        }
        if (paths_.empty()) text = "No image files selected. Choose files explicitly; folders are not traversed.";
        else if (text.size() >= kMaximumRenderedBytes) text.append("\n[Selection display reached its 512 KiB limit.]\n");
        selection_->value(text.c_str());
    }

    void clear_pair_images() {
        if (left_image_box_ != nullptr) left_image_box_->image(nullptr);
        if (right_image_box_ != nullptr) right_image_box_->image(nullptr);
        left_image_.reset();
        right_image_.reset();
        if (left_image_box_ != nullptr) left_image_box_->redraw();
        if (right_image_box_ != nullptr) right_image_box_->redraw();
    }

    void clear_analysis(std::string_view reason) {
        clear_pair_images();
        result_.reset();
        cluster_list_->clear();
        pair_list_->clear();
        image_list_->clear();
        cluster_detail_->value("No current cluster report. Run the analysis after changing the selection or settings.");
        pair_detail_->value("No current candidate pairs.");
        image_detail_->value("No current image inventory.");
        left_image_caption_->copy_label("Image A");
        right_image_caption_->copy_label("Image B");
        summary_->copy_label("No analysis report yet.");
        set_status(reason);
    }

    void choose_files() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose local images for visual similarity review");
        chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
        chooser.options(0);
        chooser.filter("Raster images\t*.png *.jpg *.jpeg *.bmp *.tif *.tiff *.webp\nAll files\t*");
        const int status = chooser.show();
        if (status != 0) {
            if (chooser.error() != 0) set_status("The native image picker could not open.");
            return;
        }
        const int count = chooser.count();
        if (count <= 0) return;
        std::size_t added = 0U;
        for (int index = 0; index < count; ++index) {
            const char* raw = chooser.filename(index);
            if (raw == nullptr || raw[0] == '\0') continue;
            const std::string value(raw);
            if (value.size() > kMaximumPathBytes) {
                set_status("A selected path exceeds the 16 KiB path limit and was skipped.");
                continue;
            }
            try {
                const auto path = std::filesystem::u8path(value).lexically_normal();
                if (path.empty() || path.filename().empty()) continue;
                if (std::find(paths_.begin(), paths_.end(), path) != paths_.end()) continue;
                if (paths_.size() >= kMaximumSelectedImages) {
                    set_status("The 250-image selection limit has been reached.");
                    break;
                }
                paths_.push_back(path);
                ++added;
            } catch (const std::exception&) {
                set_status("A selected path could not be represented as UTF-8 and was skipped.");
            }
        }
        render_selection();
        if (added > 0U) {
            clear_analysis("Selection updated. Find candidates to build a fresh review report.");
            set_status(std::to_string(paths_.size()) + " image(s) selected. Inputs remain local and unchanged.");
        }
    }

    void clear_files() {
        if (busy_) return;
        paths_.clear();
        render_selection();
        clear_analysis("Selection cleared. No files were changed.");
    }

    [[nodiscard]] std::optional<visual::VisualDuplicateOptions> read_options() {
        std::size_t likely{};
        std::size_t margin{};
        std::size_t comparisons{};
        if (!parse_integer(*likely_distance_, 0U, 64U, likely)) {
            set_status("Likely Hamming distance must be an integer from 0 through 64.");
            return std::nullopt;
        }
        if (!parse_integer(*uncertainty_margin_, 0U, 64U, margin)) {
            set_status("Uncertainty margin must be an integer from 0 through 64.");
            return std::nullopt;
        }
        if (likely + margin > 64U) {
            set_status("Likely distance plus uncertainty margin cannot exceed 64 bits.");
            return std::nullopt;
        }
        if (!parse_integer(*pair_budget_, 1U, visual::kVisualDuplicateHardMaximumPairComparisons, comparisons)) {
            set_status("Pair comparison budget must be from 1 through 500,000.");
            return std::nullopt;
        }
        visual::VisualDuplicateOptions options;
        options.maximum_images = kMaximumSelectedImages;
        options.maximum_pixels_per_image = kMaximumPixelsPerImage;
        options.maximum_total_pixels = kMaximumTotalPixels;
        options.maximum_source_reference_bytes = 32U;
        options.likely_hamming_distance = static_cast<std::uint8_t>(likely);
        options.uncertainty_margin = static_cast<std::uint8_t>(margin);
        options.maximum_pair_comparisons = comparisons;
        options.maximum_candidate_pairs = kMaximumCandidatePairs;
        return options;
    }

    void start_analysis() {
        if (busy_) return;
        if (paths_.size() < 2U) {
            set_status("Select at least two image files before finding candidates.");
            return;
        }
        auto options = read_options();
        if (!options.has_value()) return;
        clear_analysis("Decoding and comparing the bounded local image selection…");
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        const auto selected_paths = paths_;
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        busy_ = true;
        set_controls(true);
        set_status("Decoding and comparing images locally. Cancel is available.");
        try {
            worker_ = std::jthread([this, selected_paths, options = *options, token](std::stop_token thread_stop) {
                Completion completion;
                try {
                    completion = decode_and_cluster(selected_paths, options, token);
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "Image clustering stopped after a bounded processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "Image clustering stopped after a bounded processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.result.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                  "Visual duplicate analysis was cancelled. No partial results are shown.");
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(completion);
            });
            schedule_poll();
        } catch (const std::exception&) {
            busy_ = false;
            set_controls(false);
            set_status("The local image-analysis worker could not be started.");
        }
    }

    void set_controls(bool busy) {
        if (busy) {
            choose_button_->deactivate();
            clear_button_->deactivate();
            analyze_button_->deactivate();
            likely_distance_->deactivate();
            uncertainty_margin_->deactivate();
            pair_budget_->deactivate();
            cancel_button_->activate();
        } else {
            choose_button_->activate();
            clear_button_->activate();
            analyze_button_->activate();
            likely_distance_->activate();
            uncertainty_margin_->activate();
            pair_budget_->activate();
            cancel_button_->deactivate();
        }
    }

    void perform(Action action) {
        switch (action) {
        case Action::choose_files:
            choose_files();
            break;
        case Action::clear_files:
            clear_files();
            break;
        case Action::analyze:
            start_analysis();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. Decoding or pair comparison is stopping.");
            }
            break;
        case Action::settings_changed:
            if (!busy_ && result_.has_value()) clear_analysis("Settings changed. Find candidates to create a fresh report.");
            break;
        case Action::cluster_selected:
            display_cluster();
            break;
        case Action::pair_selected:
            display_selected_pair();
            break;
        case Action::image_selected:
            display_selected_image();
            break;
        }
    }

    void display_summary(const visual::VisualDuplicateReport& report) {
        std::ostringstream text;
        text << "Decoded images: " << report.images.size() << "  |  Likely-match clusters: " << report.clusters.size()
             << "  |  Candidate pairs: " << report.candidate_pairs.size() << " (likely " << report.likely_pair_count
             << ", uncertain " << report.uncertain_pair_count << ")  |  Pair comparisons: " << report.pair_comparisons
             << "\nAlgorithm: " << report.fingerprint_algorithm
             << "\nThresholds: likely Hamming ≤ " << static_cast<unsigned>(report.likely_hamming_distance)
             << ", uncertainty margin " << static_cast<unsigned>(report.uncertainty_margin)
             << ". A normalized score is a similarity signal, not a probability or proof of identical pixels.";
        if (report.pair_comparisons_truncated) text << "\nPair comparisons stopped at the configured work limit.";
        if (report.candidate_pairs_truncated) text << "\nAdditional candidate pairs were omitted at the configured result limit.";
        if (report.clusters_may_be_incomplete) text << "\nClusters may be incomplete because the pair scan or candidate list was truncated.";
        summary_->copy_label(safe_display(text.str(), 2U << 10U, true).c_str());
    }

    void render_report() {
        if (!result_) return;
        const auto& report = result_->report;
        display_summary(report);
        cluster_list_->clear();
        pair_list_->clear();
        image_list_->clear();
        for (std::size_t index = 0U; index < report.clusters.size(); ++index) {
            const auto& cluster = report.clusters[index];
            std::ostringstream label;
            label << "Cluster " << index + 1U << "  " << cluster.image_indexes.size() << " image(s)"
                  << "  " << cluster.likely_pair_indexes.size() << " likely link(s)";
            if (cluster.contains_low_detail_image) label << "  [contains low-detail image]";
            cluster_list_->add(label.str().c_str());
        }
        for (std::size_t index = 0U; index < report.candidate_pairs.size(); ++index) {
            const auto label = pair_label(report.candidate_pairs[index], paths_, index);
            pair_list_->add(safe_display(label, 460U).c_str());
        }
        for (std::size_t index = 0U; index < report.images.size(); ++index) {
            const auto label = image_label(report.images[index], paths_[index], index);
            image_list_->add(safe_display(label, 460U).c_str());
        }
        if (!report.clusters.empty()) {
            cluster_list_->select(1);
            display_cluster();
        } else {
            cluster_detail_->value("No likely-match clusters were produced. Uncertain pairs are listed separately and remain review candidates.");
        }
        if (!report.candidate_pairs.empty()) {
            pair_list_->select(1);
            display_selected_pair();
        } else {
            pair_detail_->value("No image pairs fell within the configured likely or uncertainty range.");
            clear_pair_images();
        }
        if (!report.images.empty()) {
            image_list_->select(1);
            display_selected_image();
        }
        page_->redraw();
    }

    void display_cluster() {
        if (!result_ || cluster_list_->value() <= 0) return;
        const auto index = static_cast<std::size_t>(cluster_list_->value() - 1);
        const auto& report = result_->report;
        if (index >= report.clusters.size()) return;
        const auto& cluster = report.clusters[index];
        std::string text = "Likely-match cluster " + std::to_string(index + 1U) + "\n"
            "These connected components contain likely-match links only. Review the source images before drawing conclusions.\n\nImages\n";
        for (const auto image_index : cluster.image_indexes) {
            if (image_index >= report.images.size() || image_index >= paths_.size()) continue;
            const auto& image = report.images[image_index];
            append_bounded(text, "• Image " + std::to_string(image_index + 1U) + ": " +
                                  safe_display(path_utf8(paths_[image_index])) + " (" +
                                  std::to_string(image.width) + "×" + std::to_string(image.height) +
                                  (image.low_detail ? ", low detail)\n" : ")\n"));
        }
        append_bounded(text, "\nLikely pair links\n");
        for (const auto pair_index : cluster.likely_pair_indexes) {
            if (pair_index >= report.candidate_pairs.size()) continue;
            const auto label = pair_label(report.candidate_pairs[pair_index], paths_, pair_index);
            append_bounded(text, "Pair " + std::to_string(pair_index + 1U) + ": " + safe_display(label, 400U) + "\n");
        }
        if (cluster.contains_low_detail_image) append_bounded(text, "\nAt least one member has low visual detail; interpret the group conservatively.\n");
        if (text.size() >= kMaximumRenderedBytes) text.append("\n[Cluster detail reached the 512 KiB display limit.]\n");
        cluster_detail_->value(text.c_str());
    }

    void install_image_preview(std::size_t index, Fl_Box* box, Fl_Box* caption,
                               std::unique_ptr<Fl_RGB_Image>& retained) {
        if (!result_ || index >= result_->decoded_images.size() || box == nullptr) return;
        const auto& image = result_->decoded_images[index];
        if (image.width == 0U || image.height == 0U || image.row_stride > static_cast<std::size_t>(std::numeric_limits<int>::max())) return;
        auto preview = std::make_unique<Fl_RGB_Image>(image.rgb24.data(), static_cast<int>(image.width),
                                                      static_cast<int>(image.height), 3,
                                                      static_cast<int>(image.row_stride));
        preview->scale(std::max(32, box->w() - 12), std::max(32, box->h() - 12), 1, 1);
        retained = std::move(preview);
        box->image(retained.get());
        if (caption != nullptr) {
            caption->copy_label(("Image " + std::to_string(index + 1U) + " — " +
                                 safe_display(path_utf8(paths_[index].filename()), 100U)).c_str());
        }
        box->redraw();
    }

    void display_selected_pair() {
        if (!result_ || pair_list_->value() <= 0) return;
        const auto index = static_cast<std::size_t>(pair_list_->value() - 1);
        const auto& report = result_->report;
        if (index >= report.candidate_pairs.size()) return;
        const auto& pair = report.candidate_pairs[index];
        if (pair.left_image_index >= report.images.size() || pair.right_image_index >= report.images.size() ||
            pair.left_image_index >= paths_.size() || pair.right_image_index >= paths_.size()) {
            pair_detail_->value("The report contains an invalid image index. No preview is available.");
            clear_pair_images();
            return;
        }
        const auto& left = report.images[pair.left_image_index];
        const auto& right = report.images[pair.right_image_index];
        std::ostringstream detail;
        detail << "Candidate pair " << index + 1U << " — " << visual::to_string(pair.classification)
               << "\nImage A: " << safe_display(path_utf8(paths_[pair.left_image_index]))
               << "\nImage B: " << safe_display(path_utf8(paths_[pair.right_image_index]))
               << "\nHamming distance: " << static_cast<unsigned>(pair.hamming_distance) << " of 64 bits"
               << "\nNormalized perceptual similarity score: " << std::fixed << std::setprecision(4)
               << pair.perceptual_similarity_score
               << "\nImage A: " << left.width << "×" << left.height << ", "
               << (left.low_detail ? "low detail" : "detail available")
               << "\nImage B: " << right.width << "×" << right.height << ", "
               << (right.low_detail ? "low detail" : "detail available")
               << "\nCrop windows: A " << visual::to_string(pair.left_crop_window) << ", B "
               << visual::to_string(pair.right_crop_window)
               << "\nRotation variants: A " << static_cast<int>(pair.left_rotation_degrees) << "°, B "
               << static_cast<int>(pair.right_rotation_degrees) << "°"
               << "\n\nA likely or uncertain label is a review hint. It does not establish shared source pixels or exact byte identity.";
        pair_detail_->value(detail.str().c_str());
        clear_pair_images();
        install_image_preview(pair.left_image_index, left_image_box_, left_image_caption_, left_image_);
        install_image_preview(pair.right_image_index, right_image_box_, right_image_caption_, right_image_);
    }

    void display_selected_image() {
        if (!result_ || image_list_->value() <= 0) return;
        const auto index = static_cast<std::size_t>(image_list_->value() - 1);
        const auto& report = result_->report;
        if (index >= report.images.size() || index >= paths_.size()) return;
        const auto& image = report.images[index];
        std::ostringstream detail;
        detail << "Image " << index + 1U << "\nPath: " << safe_display(path_utf8(paths_[index]))
               << "\nDimensions: " << image.width << "×" << image.height
               << "\nLuminance standard deviation: " << std::fixed << std::setprecision(4)
               << image.luminance_standard_deviation
               << "\nLow detail: " << (image.low_detail ? "yes; a visual collision remains uncertain" : "no")
               << "\n\nFingerprint variants\n";
        for (std::size_t variant = 0U; variant < image.fingerprints.size(); ++variant) {
            const auto& fingerprint = image.fingerprints[variant];
            detail << variant + 1U << ". " << visual::to_string(fingerprint.crop_window)
                   << ", rotation " << static_cast<int>(fingerprint.rotation_degrees)
                   << "°, dHash " << fingerprint_hex(fingerprint.bits) << '\n';
        }
        image_detail_->value(detail.str().c_str());
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(completion_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        if (!completed) return;
        if (worker_.joinable()) worker_.join();
        busy_ = false;
        set_controls(false);
        if (completed->error) {
            const auto message = "Analysis incomplete — " + nudglet::to_string(completed->error->code) +
                ": " + completed->error->message + "\n\nNo files were changed.";
            pair_detail_->value(safe_display(message, 16U << 10U, true).c_str());
            set_status("Analysis incomplete. Review the message in Candidate pairs.");
            return;
        }
        if (!completed->result) {
            set_status("No complete report was produced.");
            return;
        }
        result_ = std::move(completed->result);
        render_report();
        const auto& report = result_->report;
        set_status("Analysis complete: " + std::to_string(report.clusters.size()) + " likely cluster(s), " +
                   std::to_string(report.candidate_pairs.size()) + " candidate pair(s). Inputs were unchanged.");
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Tabs* views_{};
    Fl_Group* clusters_page_{};
    Fl_Group* pairs_page_{};
    Fl_Group* inventory_page_{};
    Fl_Button* choose_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* analyze_button_{};
    Fl_Button* cancel_button_{};
    Fl_Input* likely_distance_{};
    Fl_Input* uncertainty_margin_{};
    Fl_Input* pair_budget_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Multiline_Output* selection_{};
    Fl_Browser* cluster_list_{};
    Fl_Multiline_Output* cluster_detail_{};
    Fl_Browser* pair_list_{};
    Fl_Multiline_Output* pair_detail_{};
    Fl_Box* left_image_caption_{};
    Fl_Box* right_image_caption_{};
    Fl_Box* left_image_box_{};
    Fl_Box* right_image_box_{};
    std::unique_ptr<Fl_RGB_Image> left_image_;
    std::unique_ptr<Fl_RGB_Image> right_image_;
    Fl_Browser* image_list_{};
    Fl_Multiline_Output* image_detail_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    std::vector<std::filesystem::path> paths_;
    std::optional<RunResult> result_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::stop_source cancellation_;
    std::jthread worker_;
    bool busy_{};
    bool poll_scheduled_{};
};

VisualDuplicateClustererWorkspace::VisualDuplicateClustererWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

VisualDuplicateClustererWorkspace::~VisualDuplicateClustererWorkspace() = default;

} // namespace nudglet::desktop
