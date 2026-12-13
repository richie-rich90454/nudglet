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

#include "pem_bundle_inspector_workspace.h"

#include "nudglet/diagnostics/pem_bundle_inspector.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Progress.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <limits>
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

namespace nudglet::desktop {
namespace {

namespace pem = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumSelectedFiles = 16U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kRowsPerPage = 32U;
constexpr std::size_t kMaximumDetailBytes = 48U << 10U;
constexpr std::size_t kMaximumSummaryBytes = 12U << 10U;

enum class Action { choose_files, inspect, cancel, clear, previous_page, next_page };
enum class EntryKind { file_summary, block, finding, certificate_link, file_error };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct FileReport {
    std::string display_name;
    pem::PemBundleInspectorReport report;
};

struct FileError {
    std::string display_name;
    std::string message;
};

struct Entry {
    EntryKind kind{EntryKind::file_summary};
    std::size_t file_index{};
    std::size_t item_index{};
};

struct Completion {
    std::vector<FileReport> reports;
    std::vector<FileError> errors;
    bool cancelled{};
    std::string status;
    std::string summary;
};

void wipe_string(std::string& value) noexcept {
    volatile char* cursor = value.empty() ? nullptr : value.data();
    for (std::size_t index = 0U; index < value.size(); ++index) cursor[index] = '\0';
    value.clear();
}

struct StringWiper {
    std::string& value;
    ~StringWiper() { wipe_string(value); }
};

template <std::size_t Size> struct BufferWiper {
    std::array<char, Size>& value;
    ~BufferWiper() {
        volatile char* cursor = value.data();
        for (std::size_t index = 0U; index < Size; ++index) cursor[index] = '\0';
    }
};

void wipe_report(FileReport& file) noexcept {
    wipe_string(file.display_name);
    for (auto& block : file.report.blocks) {
        wipe_string(block.label);
        if (block.certificate.has_value()) {
            auto& certificate = *block.certificate;
            wipe_string(certificate.subject);
            wipe_string(certificate.issuer);
            wipe_string(certificate.serial_number_hex);
            wipe_string(certificate.not_before);
            wipe_string(certificate.not_after);
            wipe_string(certificate.public_key_algorithm);
            for (auto& name : certificate.subject_alt_names) wipe_string(name);
        }
        if (block.public_key.has_value()) wipe_string(block.public_key->algorithm);
        if (block.private_key.has_value()) {
            wipe_string(block.private_key->algorithm);
            if (block.private_key->curve_identifier.has_value()) wipe_string(*block.private_key->curve_identifier);
        }
    }
    for (auto& finding : file.report.findings) wipe_string(finding.message);
    for (auto& link : file.report.certificate_name_links) wipe_string(link.note);
}

void wipe_reports(std::vector<FileReport>& reports) noexcept {
    for (auto& report : reports) wipe_report(report);
    reports.clear();
}

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t limit = 2'048U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 17U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xEF\xBB\xBF", "\\uFEFF"}, {"\xE2\x80\xA8", "\\u2028"},
        {"\xE2\x80\xA9", "\\u2029"},
    }};
    std::string output;
    output.reserve(std::min(input.size(), limit));
    std::size_t offset = 0U;
    for (; offset < input.size() && output.size() < limit;) {
        bool replaced = false;
        bool stop = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                if (replacement.size() > limit - output.size()) {
                    stop = true;
                    break;
                }
                output.append(replacement);
                offset += sequence.size();
                replaced = true;
                break;
            }
        }
        if (stop) break;
        if (replaced) continue;
        const auto byte = static_cast<unsigned char>(input[offset]);
        if (input[offset] == '\n') {
            output.push_back('\n');
            ++offset;
        } else if (byte < 0x20U || byte == 0x7FU || input[offset] == '\r' || input[offset] == '\t') {
            output.push_back(' ');
            ++offset;
        } else if (input[offset] == '@') {
            if (limit - output.size() < 4U) break;
            output.append("\\x40");
            ++offset;
        } else if (byte >= 0x80U) {
            std::size_t width{};
            if (byte >= 0xC2U && byte <= 0xDFU) width = 2U;
            else if (byte >= 0xE0U && byte <= 0xEFU) width = 3U;
            else if (byte >= 0xF0U && byte <= 0xF4U) width = 4U;
            bool valid = width != 0U && input.size() - offset >= width;
            for (std::size_t index = 1U; valid && index < width; ++index) {
                valid = (static_cast<unsigned char>(input[offset + index]) & 0xC0U) == 0x80U;
            }
            if (valid && width == 3U) {
                const auto second = static_cast<unsigned char>(input[offset + 1U]);
                valid = !(byte == 0xE0U && second < 0xA0U) && !(byte == 0xEDU && second >= 0xA0U);
            }
            if (valid && width == 4U) {
                const auto second = static_cast<unsigned char>(input[offset + 1U]);
                valid = !(byte == 0xF0U && second < 0x90U) && !(byte == 0xF4U && second >= 0x90U);
            }
            if (valid && output.size() + width <= limit) {
                output.append(input.substr(offset, width));
                offset += width;
            } else {
                if (limit - output.size() < 4U) break;
                constexpr char digits[] = "0123456789ABCDEF";
                output.append("\\x");
                output.push_back(digits[byte >> 4U]);
                output.push_back(digits[byte & 0x0FU]);
                ++offset;
            }
        } else {
            output.push_back(input[offset++]);
        }
    }
    if (offset < input.size() && limit - output.size() >= 3U) output.append("...");
    return output;
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::string basename_display(const std::filesystem::path& path) {
    try {
        const auto name = path.filename().u8string();
        return safe_display(std::string_view(reinterpret_cast<const char*>(name.data()), name.size()), 512U);
    } catch (const std::exception&) {
        return "[selected PEM file]";
    }
}

[[nodiscard]] std::optional<std::string> read_local_pem(const std::filesystem::path& path,
                                                         std::stop_token cancellation,
                                                         std::string& error_text) {
    constexpr auto maximum_bytes = pem::kPemBundleInspectorMaximumInputBytes;
    std::string bytes;
    StringWiper wipe_bytes_on_failure{bytes};
#if defined(_WIN32)
    const auto& native = path.native();
    if (native.rfind(L"\\\\", 0U) == 0U ||
        (!path.root_path().empty() && GetDriveTypeW(path.root_path().c_str()) == DRIVE_REMOTE)) {
        error_text = "UNC paths and mapped network drives are not accepted; select an ordinary local file.";
        return std::nullopt;
    }
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error_text = "The selected path could not be opened as a local ordinary file.";
        return std::nullopt;
    }
    BY_HANDLE_FILE_INFORMATION information{};
    LARGE_INTEGER size{};
    const bool valid = GetFileType(file) == FILE_TYPE_DISK &&
                       GetFileInformationByHandle(file, &information) != 0 &&
                       (information.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
                       GetFileSizeEx(file, &size) != 0 && size.QuadPart >= 0 &&
                       static_cast<unsigned long long>(size.QuadPart) <= maximum_bytes;
    if (!valid) {
        CloseHandle(file);
        error_text = "Choose an ordinary local file no larger than 4 MiB; directories and reparse points are rejected.";
        return std::nullopt;
    }
    bytes.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<char, kReadChunkBytes> chunk{};
    BufferWiper wipe_chunk{chunk};
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            wipe_string(bytes);
            error_text = "Reading the selected file was cancelled.";
            return std::nullopt;
        }
        DWORD count{};
        if (ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &count, nullptr) == 0) {
            CloseHandle(file);
            wipe_string(bytes);
            error_text = "The selected file could not be read completely.";
            return std::nullopt;
        }
        if (count == 0U) break;
        if (static_cast<std::size_t>(count) > maximum_bytes - bytes.size()) {
            CloseHandle(file);
            wipe_string(bytes);
            error_text = "The selected file grew beyond the 4 MiB input limit while being read.";
            return std::nullopt;
        }
        bytes.append(chunk.data(), static_cast<std::size_t>(count));
    }
    CloseHandle(file);
#else
    const int flags = O_RDONLY | O_CLOEXEC
#ifdef O_NOFOLLOW
                      | O_NOFOLLOW
#endif
        ;
    const int file = ::open(path.c_str(), flags);
    if (file < 0) {
        error_text = errno == ELOOP ? "Symbolic links are not accepted; select an ordinary local file."
                                   : "The selected path could not be opened as a local ordinary file.";
        return std::nullopt;
    }
    struct stat info {};
    if (::fstat(file, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0 ||
        static_cast<std::uintmax_t>(info.st_size) > maximum_bytes) {
        ::close(file);
        error_text = "Choose an ordinary file no larger than 4 MiB; symbolic links and non-files are rejected.";
        return std::nullopt;
    }
    bytes.reserve(static_cast<std::size_t>(info.st_size));
    std::array<char, kReadChunkBytes> chunk{};
    BufferWiper wipe_chunk{chunk};
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(file);
            wipe_string(bytes);
            error_text = "Reading the selected file was cancelled.";
            return std::nullopt;
        }
        const auto count = ::read(file, chunk.data(), chunk.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            ::close(file);
            wipe_string(bytes);
            error_text = "The selected file could not be read completely.";
            return std::nullopt;
        }
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > maximum_bytes - bytes.size()) {
            ::close(file);
            wipe_string(bytes);
            error_text = "The selected file grew beyond the 4 MiB input limit while being read.";
            return std::nullopt;
        }
        bytes.append(chunk.data(), amount);
    }
    ::close(file);
#endif
    if (cancellation.stop_requested()) {
        wipe_string(bytes);
        error_text = "Reading the selected file was cancelled.";
        return std::nullopt;
    }
    return std::optional<std::string>(std::move(bytes));
}

void append_bounded(std::string& target, std::string_view value,
                    std::size_t limit = kMaximumDetailBytes) {
    if (target.size() >= limit) return;
    const auto amount = std::min(value.size(), limit - target.size());
    target.append(value.data(), amount);
}

[[nodiscard]] std::string block_name(const pem::PemBundleBlockPreview& block) {
    std::string result(pem::to_string(block.kind));
    result += " — ";
    result += safe_display(block.label, 128U);
    return result;
}

[[nodiscard]] std::string file_report_summary(const FileReport& file) {
    const auto& report = file.report;
    std::string summary = file.display_name + ": " + std::to_string(report.blocks.size()) + " PEM block(s), " +
                          std::to_string(report.certificate_count) + " certificate(s), " +
                          std::to_string(report.public_key_count) + " public key(s), " +
                          std::to_string(report.private_key_count) + " private-key block(s), " +
                          std::to_string(report.findings.size()) + " finding(s)";
    if (report.blocks_truncated || report.findings_truncated) summary += " — parser output truncated";
    return summary;
}

[[nodiscard]] std::string overall_summary(const Completion& completion) {
    std::size_t certificates = 0U;
    std::size_t public_keys = 0U;
    std::size_t private_keys = 0U;
    std::size_t findings = 0U;
    std::size_t links = 0U;
    std::size_t bytes = 0U;
    bool truncated = false;
    for (const auto& file : completion.reports) {
        certificates += file.report.certificate_count;
        public_keys += file.report.public_key_count;
        private_keys += file.report.private_key_count;
        findings += file.report.findings.size();
        links += file.report.certificate_name_links.size();
        bytes += file.report.input_bytes;
        truncated = truncated || file.report.blocks_truncated || file.report.findings_truncated;
    }
    std::string result = "Inspected " + std::to_string(completion.reports.size()) + " of " +
                         std::to_string(completion.reports.size() + completion.errors.size()) +
                         " selected file(s); " + std::to_string(bytes) + " input byte(s), " +
                         std::to_string(certificates) + " certificate(s), " +
                         std::to_string(public_keys) + " public key(s), " +
                         std::to_string(private_keys) + " private-key block(s), " +
                         std::to_string(findings) + " finding(s), and " + std::to_string(links) +
                         " name-link candidate(s).";
    if (completion.cancelled) result += " Cancellation stopped the batch; displayed results are partial.";
    if (truncated) result += " At least one file reached a parser block or finding limit; coverage is partial.";
    for (const auto& file : completion.reports) {
        result += "\n" + file_report_summary(file);
        if (file.report.blocks_truncated) result += " (later PEM blocks skipped)";
        if (file.report.findings_truncated) result += " (later findings skipped)";
    }
    for (const auto& error : completion.errors) {
        result += "\n" + error.display_name + ": not inspected — " + error.message;
    }
    result += "\n\nScope: parser-supported PEM boundaries, bounded X.509 fields, and public-key metadata. "
              "Certificate links compare rendered issuer and subject names within each selected file; signatures, chain trust, hostname, "
              "and revocation are not checked. Dates are parser results; only expiry is classified. "
              "Supported unencrypted RSA, EC, and DSA private-key structures are decoded only into a bounded temporary buffer that is wiped; "
              "the report contains only key type, available bit size, or curve OID. Encrypted and OpenSSH key payloads remain unsupported. "
              "Unsupported DER/X.509 fields can make metadata unavailable. "
              "No file is modified and no network request is made.";
    return safe_display(result, kMaximumSummaryBytes);
}

} // namespace

class PemBundleInspectorWorkspace::Impl final {
  public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        wipe_reports(reports_);
        {
            std::lock_guard lock(mutex_);
            if (completion_.has_value()) wipe_reports(completion_->reports);
            completion_.reset();
        }
        for (auto* context : contexts_) delete context;
        if (page_ != nullptr && parent_ != nullptr) {
            parent_->remove(page_);
            delete page_;
        }
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->perform(context->action);
        }
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        std::optional<Completion> completed;
        double fraction{};
        std::string stage;
        {
            std::lock_guard lock(self->mutex_);
            if (self->completion_.has_value()) {
                completed = std::move(self->completion_);
                self->completion_.reset();
            }
            fraction = self->progress_fraction_;
            stage = self->progress_stage_;
        }
        self->progress_->value(static_cast<float>(fraction * 100.0));
        if (self->busy_ && !stage.empty()) self->set_status(stage);
        if (completed.has_value()) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->set_controls(true);
            self->apply_completion(std::move(*completed));
        }
        if (self->busy_) Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

  private:
    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 14;
        const int full = std::max(120, width - 28);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "PEM & Certificate Bundle Inspector");
        page_->begin();
        auto* title = new Fl_Box(left, y + 8, full, 28, "PEM & Certificate Bundle Inspector");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 58,
            "Inspect explicitly selected local PEM files (up to 16 files; 4 MiB each). Review certificate names, "
            "SANs, issuers, dates, public keys, and supported unencrypted RSA/EC/DSA private-key structure. Only key type, size, or curve OID is reported; "
            "temporary decoded bytes are wiped. Encrypted and OpenSSH keys remain unsupported. This is not signature, trust, hostname, or revocation validation.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(11);

        auto* selected_heading = new Fl_Box(left, y + 97, full, 22, "Selected PEM files — local, read-only input");
        selected_heading->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        selected_heading->labelfont(FL_BOLD);
        selected_files_ = new Fl_Hold_Browser(left, y + 120, full, 72);
        selected_files_->textsize(11);

        choose_button_ = add_button(left, y + 198, 150, "Choose PEM files…", Action::choose_files);
        inspect_button_ = add_button(left + 158, y + 198, 132, "Inspect selected", Action::inspect, true);
        cancel_button_ = add_button(left + 298, y + 198, 88, "Cancel", Action::cancel);
        cancel_button_->deactivate();
        clear_button_ = add_button(left + 394, y + 198, 120, "Clear", Action::clear);
        progress_ = new Fl_Progress(left, y + 232, full, 17);
        progress_->minimum(0.0F);
        progress_->maximum(100.0F);
        progress_->value(0.0F);
        status_ = new Fl_Box(left, y + 253, full, 28, "Choose local PEM files to inspect.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        auto* result_heading = new Fl_Box(left, y + 285, full, 22,
            "Paged results — select a certificate, key, chain candidate, or finding for details");
        result_heading->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        result_heading->labelfont(FL_BOLD);
        results_ = new Fl_Hold_Browser(left, y + 309, full, std::max(80, height - 458));
        results_->textsize(11);
        results_->callback(result_selected_callback, this);

        previous_ = add_button(left, y + height - 140, 100, "Previous", Action::previous_page);
        page_label_ = new Fl_Box(left + 110, y + height - 140, 260, 30, "No report loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_ = add_button(left + 378, y + height - 140, 100, "Next", Action::next_page);
        details_ = new Fl_Multiline_Output(left, y + height - 102, full, 90, "Selected item details");
        details_->align(FL_ALIGN_TOP_LEFT);
        details_->value("No PEM file has been inspected.");

        page_->end();
        parent_->end();
        set_controls(true);
        clear_report("No PEM file has been inspected.");
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action,
                          bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 29, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto* context = new ActionContext{this, action};
        contexts_.push_back(context);
        button->callback(action_callback, context);
        return button;
    }

    static void result_selected_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_detail();
    }

    void set_status(std::string_view text) {
        const auto display = safe_display(text, 512U);
        status_->copy_label(display.c_str());
    }

    void set_controls(bool active) {
        for (auto* widget : {static_cast<Fl_Widget*>(choose_button_), static_cast<Fl_Widget*>(inspect_button_),
                             static_cast<Fl_Widget*>(clear_button_), static_cast<Fl_Widget*>(selected_files_),
                             static_cast<Fl_Widget*>(previous_), static_cast<Fl_Widget*>(next_)}) {
            if (active) widget->activate(); else widget->deactivate();
        }
        if (!active) {
            cancel_button_->activate();
            return;
        }
        cancel_button_->deactivate();
        if (selected_paths_.empty()) inspect_button_->deactivate();
        update_navigation();
    }

    void choose_files() {
        Fl_Native_File_Chooser chooser;
        chooser.title("Select local PEM certificate, key, or bundle files");
        chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
        chooser.options(0);
        chooser.filter("PEM and certificate files\t*.{pem,crt,cer,cert,key,pub,chain}\nAll files\t*");
        if (chooser.show() != 0 || chooser.count() <= 0) {
            if (chooser.errmsg() != nullptr) set_status("The local file picker could not open.");
            return;
        }
        std::size_t added = 0U;
        std::size_t skipped = 0U;
        for (int index = 0; index < chooser.count(); ++index) {
            const char* raw = chooser.filename(index);
            if (raw == nullptr || raw[0] == '\0' || std::string_view(raw).size() > kMaximumPathBytes) {
                ++skipped;
                continue;
            }
            try {
                auto path = path_from_utf8(raw);
                if (path.empty() || path.filename().empty() ||
                    std::find(selected_paths_.begin(), selected_paths_.end(), path) != selected_paths_.end()) {
                    ++skipped;
                    continue;
                }
                if (selected_paths_.size() >= kMaximumSelectedFiles) {
                    skipped += static_cast<std::size_t>(chooser.count() - index);
                    break;
                }
                selected_paths_.push_back(std::move(path));
                selected_files_->add(basename_display(selected_paths_.back()).c_str());
                ++added;
            } catch (const std::exception&) {
                ++skipped;
            }
        }
        clear_report("File selection changed. Run Inspect selected to refresh the report.");
        set_controls(true);
        if (added == 0U) {
            set_status(skipped > 0U ? "No new files were added; the 16-file limit or path validation was reached."
                                    : "No files were selected.");
        } else {
            set_status("Added " + std::to_string(added) + " file(s). Only these explicitly selected paths will be read.");
        }
    }

    void inspect_selected() {
        if (selected_paths_.empty()) {
            set_status("Choose one or more local PEM files first.");
            return;
        }
        const auto paths = selected_paths_;
        clear_report("Inspection is starting…");
        launch([this, paths](std::stop_token cancellation) {
            Completion result;
            const auto total = paths.size();
            for (std::size_t index = 0U; index < total; ++index) {
                if (cancellation.stop_requested()) {
                    result.cancelled = true;
                    break;
                }
                const auto display_name = basename_display(paths[index]);
                const auto base = static_cast<double>(index) / static_cast<double>(total);
                publish_progress(base, "Reading selected PEM file " + std::to_string(index + 1U) + " of " +
                                          std::to_string(total) + ": " + display_name);
                std::string read_error;
                auto input = read_local_pem(paths[index], cancellation, read_error);
                if (!input.has_value()) {
                    if (cancellation.stop_requested()) {
                        result.cancelled = true;
                        break;
                    }
                    result.errors.push_back(FileError{display_name, std::move(read_error)});
                    continue;
                }
                StringWiper wipe_input{*input};
                publish_progress(base + 0.25 / static_cast<double>(total),
                                 "Parsing bounded PEM structure for " + display_name);
                auto inspected = pem::inspect_pem_bundle(*input, cancellation);
                if (cancellation.stop_requested()) {
                    result.cancelled = true;
                    break;
                }
                if (const auto* error = std::get_if<nudglet::OperationError>(&inspected)) {
                    result.errors.push_back(FileError{display_name, safe_display(error->message, 1'024U)});
                    continue;
                }
                result.reports.push_back(FileReport{display_name,
                    std::get<pem::PemBundleInspectorReport>(std::move(inspected))});
            }
            result.summary = overall_summary(result);
            if (result.cancelled) {
                result.status = result.reports.empty()
                    ? "Inspection cancelled; no report was produced."
                    : "Inspection cancelled; completed-file results are shown and remaining files were not read.";
            } else if (result.errors.empty()) {
                result.status = "Selected files inspected locally; review parser findings and limitations.";
            } else {
                result.status = "Inspection finished with file-level coverage gaps; review skipped files and parser limits.";
            }
            publish_progress(1.0, "PEM inspection finished");
            return result;
        });
    }

    template <typename Work> void launch(Work work) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
            progress_fraction_ = 0.0;
            progress_stage_ = "Starting local PEM inspection";
        }
        busy_ = true;
        set_controls(false);
        cancel_button_->activate();
        progress_->value(0.0F);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token cancellation) mutable {
            Completion result;
            try {
                result = work(cancellation);
            } catch (const std::exception&) {
                result.status = "Inspection failed safely; no additional report was retained.";
                result.summary = result.status;
            } catch (...) {
                result.status = "Inspection failed with an unknown safe diagnostic.";
                result.summary = result.status;
            }
            {
                std::lock_guard lock(mutex_);
                completion_ = std::move(result);
            }
        });
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void publish_progress(double fraction, std::string_view stage) {
        std::lock_guard lock(mutex_);
        progress_fraction_ = std::clamp(fraction, 0.0, 1.0);
        progress_stage_ = safe_display(stage, 512U);
    }

    void apply_completion(Completion completion) {
        set_status(completion.status);
        if (completion.reports.empty() && completion.errors.empty()) {
            clear_report(completion.summary.empty() ? completion.status : completion.summary);
            set_status(completion.status);
            return;
        }
        reports_ = std::move(completion.reports);
        errors_ = std::move(completion.errors);
        rebuild_entries();
        page_index_ = 0U;
        details_->value(safe_display(completion.summary, kMaximumSummaryBytes).c_str());
        refresh_results();
        set_status(completion.status);
        progress_->value(100.0F);
        if (completion.cancelled) progress_->value(0.0F);
    }

    void rebuild_entries() {
        entries_.clear();
        for (std::size_t file_index = 0U; file_index < reports_.size(); ++file_index) {
            entries_.push_back(Entry{EntryKind::file_summary, file_index, 0U});
            const auto& report = reports_[file_index].report;
            for (std::size_t index = 0U; index < report.blocks.size(); ++index)
                entries_.push_back(Entry{EntryKind::block, file_index, index});
            for (std::size_t index = 0U; index < report.findings.size(); ++index)
                entries_.push_back(Entry{EntryKind::finding, file_index, index});
            for (std::size_t index = 0U; index < report.certificate_name_links.size(); ++index)
                entries_.push_back(Entry{EntryKind::certificate_link, file_index, index});
        }
        for (std::size_t index = 0U; index < errors_.size(); ++index)
            entries_.push_back(Entry{EntryKind::file_error, index, 0U});
    }

    void update_navigation() {
        if (entries_.empty()) {
            previous_->deactivate();
            next_->deactivate();
            page_label_->copy_label(reports_.empty() && errors_.empty() ? "No report loaded" : "No entries");
            return;
        }
        const auto pages = (entries_.size() + kRowsPerPage - 1U) / kRowsPerPage;
        const std::string label = "Page " + std::to_string(page_index_ + 1U) + " of " +
                                  std::to_string(pages) + "  —  " + std::to_string(entries_.size()) + " entries";
        page_label_->copy_label(label.c_str());
        if (page_index_ == 0U) previous_->deactivate(); else previous_->activate();
        if (page_index_ + 1U >= pages) next_->deactivate(); else next_->activate();
    }

    [[nodiscard]] std::string entry_label(const Entry& entry) const {
        if (entry.kind == EntryKind::file_error) {
            const auto& error = errors_[entry.file_index];
            return "[" + error.display_name + "] File not inspected — " + safe_display(error.message, 160U);
        }
        const auto& file = reports_[entry.file_index];
        const auto& report = file.report;
        const auto prefix = "[" + file.display_name + "] ";
        switch (entry.kind) {
        case EntryKind::file_summary:
            return prefix + file_report_summary(file);
        case EntryKind::block: {
            const auto& block = report.blocks[entry.item_index];
            const auto line = std::to_string(block.line_number);
            return prefix + "Block " + std::to_string(block.block_index + 1U) + ": " + block_name(block) +
                   " · line " + line + (block.boundary_valid ? " · boundaries OK" : " · boundary issue") +
                   (block.base64_valid ? " · base64 OK" : " · base64 issue");
        }
        case EntryKind::finding: {
            const auto& finding = report.findings[entry.item_index];
            return prefix + "Finding · " + std::string(pem::to_string(finding.kind)) + " · line " +
                   std::to_string(finding.line_number);
        }
        case EntryKind::certificate_link: {
            const auto& link = report.certificate_name_links[entry.item_index];
            return prefix + "Name-link candidate · issuer block " + std::to_string(link.issuer_certificate_index + 1U) +
                   " → subject block " + std::to_string(link.subject_certificate_index + 1U);
        }
        case EntryKind::file_error: break;
        }
        return prefix + "PEM item";
    }

    [[nodiscard]] std::string entry_detail(const Entry& entry) const {
        std::string detail;
        if (entry.kind == EntryKind::file_error) {
            const auto& error = errors_[entry.file_index];
            detail = "File not inspected: " + error.display_name + "\n" + error.message +
                     "\n\nNo report was produced for this file.";
            return safe_display(detail, kMaximumDetailBytes);
        }
        const auto& file = reports_[entry.file_index];
        const auto& report = file.report;
        detail = file_report_summary(file) + "\n";
        switch (entry.kind) {
        case EntryKind::file_summary:
            append_bounded(detail, "\nInput bytes: " + std::to_string(report.input_bytes) +
                                   "\nBlocks returned: " + std::to_string(report.blocks.size()) +
                                   "\nFindings returned: " + std::to_string(report.findings.size()) +
                                   "\nName-link candidates: " + std::to_string(report.certificate_name_links.size()) +
                                   "\nBlock coverage: " + (report.blocks_truncated ? "truncated at parser limit" : "within parser block limit") +
                                   "\nFinding coverage: " + (report.findings_truncated ? "truncated at parser limit" : "within parser finding limit") +
                                   "\nCryptographic verification: not performed\nTrust evaluation: not performed.");
            break;
        case EntryKind::block: {
            const auto& block = report.blocks[entry.item_index];
            append_bounded(detail, "\n\nBlock: " + block_name(block) +
                                   "\nLocation: line " + std::to_string(block.line_number) +
                                   ", byte offset " + std::to_string(block.byte_offset) +
                                   ", " + std::to_string(block.byte_length) + " source byte(s)" +
                                   "\nBoundary structure: " + (block.boundary_valid ? "valid" : "malformed or incomplete") +
                                   "\nBase64 structure: " + (block.base64_valid ? "valid" : "invalid or incomplete") +
                                   "\nEncoded payload length: " + std::to_string(block.encoded_payload_bytes) +
                                   " bytes; decoded length: " + std::to_string(block.decoded_payload_bytes) + " bytes.");
            if (block.kind == pem::PemBundleBlockKind::private_key) {
                append_bounded(detail, block.private_key.has_value()
                    ? "\nPrivate-key structure: supported unencrypted ASN.1 fields were inspected through a temporary decoded buffer, which was wiped. Key material is not reported."
                    : "\nPrivate-key structure: no supported unencrypted ASN.1 structure was reported; key material was not retained.");
                append_bounded(detail, block.encrypted_private_key
                    ? "\nEncryption hint: an encrypted-key label or legacy encryption header was present."
                    : "\nEncryption hint: no encrypted-key label/header was detected; this does not establish key usability.");
                if (block.private_key.has_value()) {
                    append_bounded(detail, "\nPrivate-key algorithm: " + safe_display(block.private_key->algorithm, 32U));
                    if (block.private_key->key_bits.has_value()) {
                        append_bounded(detail, "\nPrivate-key size: " + std::to_string(*block.private_key->key_bits) + " bits");
                    }
                    if (block.private_key->curve_identifier.has_value()) {
                        append_bounded(detail, "\nCurve identifier (OID): " +
                                               safe_display(*block.private_key->curve_identifier, 128U));
                    }
                }
            }
            if (block.kind == pem::PemBundleBlockKind::public_key && block.public_key.has_value()) {
                append_bounded(detail, "\nPublic-key algorithm: " + safe_display(block.public_key->algorithm, 256U) +
                                       "\nPublic-key size: " + (block.public_key->key_bits.has_value()
                                           ? std::to_string(*block.public_key->key_bits) + " bits"
                                           : "not available"));
            }
            if (block.certificate.has_value()) {
                const auto& certificate = *block.certificate;
                append_bounded(detail, "\n\nCertificate metadata (displayed values may identify a person or service):" +
                                       std::string("\nSubject: ") + safe_display(certificate.subject, 4'096U) +
                                       "\nIssuer: " + safe_display(certificate.issuer, 4'096U) +
                                       "\nSerial number: " + safe_display(certificate.serial_number_hex, 256U) +
                                       "\nNot before (UTC): " + safe_display(certificate.not_before, 64U) +
                                       "\nNot after (UTC): " + safe_display(certificate.not_after, 64U) +
                                       "\nExpiry status at inspection: " +
                                           (certificate.expired.has_value() ? (*certificate.expired ? "expired" : "not expired")
                                                                            : "not determined") +
                                       "\nCertificate public-key algorithm: " + safe_display(certificate.public_key_algorithm, 256U) +
                                       "\nCertificate public-key size: " + (certificate.public_key_bits.has_value()
                                           ? std::to_string(*certificate.public_key_bits) + " bits" : "not available"));
                append_bounded(detail, "\nSubject alternative names (" +
                                       std::to_string(certificate.subject_alt_names.size()) + " supported shown):");
                for (const auto& san : certificate.subject_alt_names) {
                    append_bounded(detail, "\n  " + safe_display(san, 1'024U));
                    if (detail.size() >= kMaximumDetailBytes - 64U) break;
                }
                if (certificate.unsupported_subject_alt_name_count != 0U)
                    append_bounded(detail, "\nUnsupported SAN entries: " +
                                           std::to_string(certificate.unsupported_subject_alt_name_count));
                if (certificate.san_list_truncated)
                    append_bounded(detail, "\nSAN display list was truncated at the parser's 256-name bound.");
                append_bounded(detail, "\n\nDates and names are parser metadata. The expiry flag compares notAfter to the local clock at inspection; notBefore is shown but not classified. No signature, trust-chain, hostname, or revocation check was made.");
            }
            break;
        }
        case EntryKind::finding: {
            const auto& finding = report.findings[entry.item_index];
            append_bounded(detail, "\n\nFinding: " + std::string(pem::to_string(finding.kind)) +
                                   "\nLocation: line " + std::to_string(finding.line_number) +
                                   ", byte offset " + std::to_string(finding.byte_offset) +
                                   ", " + std::to_string(finding.byte_length) + " byte(s)" +
                                   "\nDiagnostic: " + safe_display(finding.message, 2'048U));
            break;
        }
        case EntryKind::certificate_link: {
            const auto& link = report.certificate_name_links[entry.item_index];
            append_bounded(detail, "\n\nCandidate issuer certificate block: " +
                                   std::to_string(link.issuer_certificate_index + 1U) +
                                   "\nCandidate subject certificate block: " +
                                   std::to_string(link.subject_certificate_index + 1U) +
                                   "\nRendered names match: " + (link.issuer_subject_names_match ? "yes" : "no") +
                                   "\nInterpretation: " + safe_display(link.note, 1'024U) +
                                   "\nThis is an ordering/name comparison only. It does not validate a certificate signature or chain trust.");
            break;
        }
        case EntryKind::file_error: break;
        }
        return safe_display(detail, kMaximumDetailBytes);
    }

    void refresh_results() {
        results_->clear();
        const auto start = page_index_ * kRowsPerPage;
        const auto end = std::min(entries_.size(), start + kRowsPerPage);
        for (std::size_t index = start; index < end; ++index) {
            const auto label = safe_display(entry_label(entries_[index]), 1'024U);
            results_->add(label.c_str());
        }
        update_navigation();
    }

    void show_selected_detail() {
        const int selected = results_->value();
        if (selected <= 0) return;
        const auto index = page_index_ * kRowsPerPage + static_cast<std::size_t>(selected - 1);
        if (index >= entries_.size()) return;
        const auto detail = entry_detail(entries_[index]);
        details_->value(detail.c_str());
    }

    void clear_report(std::string_view message) {
        wipe_reports(reports_);
        errors_.clear();
        entries_.clear();
        page_index_ = 0U;
        results_->clear();
        details_->value(safe_display(message, kMaximumSummaryBytes).c_str());
        progress_->value(0.0F);
        update_navigation();
    }

    void clear_all() {
        if (worker_.joinable()) return;
        selected_paths_.clear();
        selected_files_->clear();
        clear_report("Selected file list and report were cleared.");
        set_controls(true);
        set_status("Selection and report cleared; no source file was modified.");
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_files: choose_files(); break;
        case Action::inspect: inspect_selected(); break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested. Reading and parsing stop at bounded safe points.");
            }
            break;
        case Action::clear: clear_all(); break;
        case Action::previous_page:
            if (page_index_ > 0U) {
                --page_index_;
                details_->value("Select a result on this page to review its sanitized details.");
            }
            refresh_results();
            break;
        case Action::next_page:
            if ((page_index_ + 1U) * kRowsPerPage < entries_.size()) {
                ++page_index_;
                details_->value("Select a result on this page to review its sanitized details.");
            }
            refresh_results();
            break;
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Hold_Browser* selected_files_{};
    Fl_Hold_Browser* results_{};
    Fl_Multiline_Output* details_{};
    Fl_Progress* progress_{};
    Fl_Box* status_{};
    Fl_Box* page_label_{};
    Fl_Button* choose_button_{};
    Fl_Button* inspect_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* previous_{};
    Fl_Button* next_{};
    std::vector<ActionContext*> contexts_;
    std::vector<std::filesystem::path> selected_paths_;
    std::vector<FileReport> reports_;
    std::vector<FileError> errors_;
    std::vector<Entry> entries_;
    std::size_t page_index_{};
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    double progress_fraction_{};
    std::string progress_stage_;
    bool busy_{};
};

PemBundleInspectorWorkspace::PemBundleInspectorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

PemBundleInspectorWorkspace::~PemBundleInspectorWorkspace() = default;

} // namespace nudglet::desktop
