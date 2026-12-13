// SPDX-License-Identifier: GPL-3.0-only
#include "true_pdf_redaction_command.h"

#include "nudglet/diagnostics/true_pdf_redaction_qpdf_backend.h"
#include "nudglet/platform/user_directories.h"
#include "nudglet/workers/pdfium_worker_client.h"

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>
#include <openssl/crypto.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using json = nlohmann::json;
using namespace nudglet::diagnostics;

constexpr std::size_t kMaximumManifestBytes = 1U << 20U;
constexpr std::size_t kMaximumPasswordBytes = 4U << 10U;
constexpr std::size_t kMaximumIdentifierBytes = kTruePdfRedactionMaximumSelectionIdBytes;

struct CommandState {
    std::string input_path;
    std::string manifest_path;
    std::string output_path;
    std::string pdfium_worker_path;
    std::string password_file_path;
    bool acknowledge_signature_invalidation{};
    bool json_output{};
};

volatile std::sig_atomic_t g_interrupted = 0;

extern "C" void signal_handler(int) { g_interrupted = 1; }

class SignalCancellation final {
public:
    explicit SignalCancellation(std::stop_source& source) : source_(&source) {
        g_interrupted = 0;
        old_interrupt_ = std::signal(SIGINT, signal_handler);
#if defined(SIGTERM)
        old_terminate_ = std::signal(SIGTERM, signal_handler);
#endif
        watcher_ = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                if (g_interrupted != 0) {
                    source_->request_stop();
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
        });
    }

    ~SignalCancellation() {
        watcher_.request_stop();
        if (watcher_.joinable()) watcher_.join();
        std::signal(SIGINT, old_interrupt_);
#if defined(SIGTERM)
        std::signal(SIGTERM, old_terminate_);
#endif
        g_interrupted = 0;
    }

    SignalCancellation(const SignalCancellation&) = delete;
    SignalCancellation& operator=(const SignalCancellation&) = delete;

private:
    std::stop_source* source_{};
    using SignalHandler = void (*)(int);
    SignalHandler old_interrupt_{SIG_DFL};
#if defined(SIGTERM)
    SignalHandler old_terminate_{SIG_DFL};
#endif
    std::jthread watcher_;
};

class SensitiveText final {
public:
    SensitiveText() = default;
    explicit SensitiveText(std::string value) : value_(std::move(value)) {}
    ~SensitiveText() { clear(); }
    SensitiveText(const SensitiveText&) = delete;
    SensitiveText& operator=(const SensitiveText&) = delete;
    SensitiveText(SensitiveText&& other) noexcept : value_(std::move(other.value_)) {}
    SensitiveText& operator=(SensitiveText&& other) noexcept {
        if (this != &other) {
            clear();
            value_ = std::move(other.value_);
        }
        return *this;
    }
    [[nodiscard]] std::string& value() noexcept { return value_; }

private:
    void clear() noexcept {
        if (!value_.empty()) OPENSSL_cleanse(value_.data(), value_.size());
        value_.clear();
    }
    std::string value_;
};

class SensitiveBytesWiper final {
public:
    explicit SensitiveBytesWiper(std::vector<std::byte>& bytes) : bytes_(&bytes) {}
    ~SensitiveBytesWiper() {
        if (bytes_ != nullptr && !bytes_->empty()) OPENSSL_cleanse(bytes_->data(), bytes_->size());
    }
    SensitiveBytesWiper(const SensitiveBytesWiper&) = delete;
    SensitiveBytesWiper& operator=(const SensitiveBytesWiper&) = delete;

private:
    std::vector<std::byte>* bytes_{};
};

class SensitiveStringWiper final {
public:
    explicit SensitiveStringWiper(std::string& value) : value_(&value) {}
    ~SensitiveStringWiper() {
        if (value_ != nullptr && !value_->empty()) OPENSSL_cleanse(value_->data(), value_->size());
    }
    SensitiveStringWiper(const SensitiveStringWiper&) = delete;
    SensitiveStringWiper& operator=(const SensitiveStringWiper&) = delete;

private:
    std::string* value_{};
};

class ManifestTargetWiper final {
public:
    explicit ManifestTargetWiper(json& document) : document_(&document) {}
    ~ManifestTargetWiper() {
        if (document_ == nullptr || !document_->is_object() || !document_->contains("selections") ||
            !(*document_)["selections"].is_array()) {
            return;
        }
        for (auto& selection : (*document_)["selections"]) {
            if (!selection.is_object() || !selection.contains("selector_value") ||
                !selection["selector_value"].is_string()) {
                continue;
            }
            auto& value = selection["selector_value"].get_ref<std::string&>();
            if (!value.empty()) OPENSSL_cleanse(value.data(), value.size());
            value.clear();
        }
    }
    ManifestTargetWiper(const ManifestTargetWiper&) = delete;
    ManifestTargetWiper& operator=(const ManifestTargetWiper&) = delete;

private:
    json* document_{};
};

class SelectionTargetWiper final {
public:
    explicit SelectionTargetWiper(std::vector<TruePdfRedactionSelection>& selections)
        : selections_(&selections) {}
    ~SelectionTargetWiper() {
        if (selections_ == nullptr) return;
        for (auto& selection : *selections_) {
            if (!selection.selector_value.empty()) {
                OPENSSL_cleanse(selection.selector_value.data(), selection.selector_value.size());
                selection.selector_value.clear();
            }
        }
    }
    SelectionTargetWiper(const SelectionTargetWiper&) = delete;
    SelectionTargetWiper& operator=(const SelectionTargetWiper&) = delete;

private:
    std::vector<TruePdfRedactionSelection>* selections_{};
};

void fail(std::string_view message, int& exit_code) {
    std::cout << json{{"error", message}}.dump(2) << '\n';
    exit_code = 2;
}

[[nodiscard]] bool allowed_keys(const json& value, std::initializer_list<std::string_view> allowed) {
    if (!value.is_object()) return false;
    return std::all_of(value.begin(), value.end(), [&](const auto& entry) {
        return std::find(allowed.begin(), allowed.end(), entry.key()) != allowed.end();
    });
}

[[nodiscard]] bool read_bounded_bytes(const std::filesystem::path& path, std::size_t maximum,
                                      std::vector<std::byte>& output, std::string& error) {
    std::error_code ec;
    const auto link_status = std::filesystem::symlink_status(path, ec);
    if (ec || std::filesystem::is_symlink(link_status) || !std::filesystem::is_regular_file(link_status)) {
        error = "The selected input must be a regular non-symbolic-link file.";
        return false;
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > maximum || size > std::numeric_limits<std::size_t>::max()) {
        error = "The selected input exceeds its supported size or could not be inspected.";
        return false;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = "The selected input could not be opened as a local file.";
        return false;
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    LARGE_INTEGER actual_size{};
    if (!GetFileInformationByHandleEx(file, FileAttributeTagInfo, &tag, sizeof(tag)) ||
        (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U ||
        !GetFileSizeEx(file, &actual_size) || actual_size.QuadPart < 0 ||
        static_cast<unsigned long long>(actual_size.QuadPart) != size) {
        CloseHandle(file);
        error = "The selected input changed or is a reparse point.";
        return false;
    }
    output.resize(static_cast<std::size_t>(size));
    std::size_t offset = 0U;
    while (offset < output.size()) {
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(output.size() - offset, 1U << 20U));
        DWORD actual = 0U;
        if (!ReadFile(file, output.data() + offset, amount, &actual, nullptr) || actual == 0U) {
            CloseHandle(file);
            output.clear();
            error = "The selected input could not be read completely.";
            return false;
        }
        offset += actual;
    }
    CloseHandle(file);
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        error = "The selected input could not be opened without following symbolic links.";
        return false;
    }
    struct stat actual_status {};
    if (::fstat(descriptor, &actual_status) != 0 || !S_ISREG(actual_status.st_mode) ||
        actual_status.st_size < 0 || static_cast<std::uintmax_t>(actual_status.st_size) != size) {
        ::close(descriptor);
        error = "The selected input changed or is not a regular file.";
        return false;
    }
    output.resize(static_cast<std::size_t>(size));
    std::size_t offset = 0U;
    while (offset < output.size()) {
        const auto amount = ::read(descriptor, output.data() + offset, output.size() - offset);
        if (amount <= 0) {
            ::close(descriptor);
            output.clear();
            error = "The selected input could not be read completely.";
            return false;
        }
        offset += static_cast<std::size_t>(amount);
    }
    ::close(descriptor);
#endif
    return true;
}

[[nodiscard]] bool read_manifest(const std::filesystem::path& path, json& document, std::string& error) {
    std::vector<std::byte> bytes;
    if (!read_bounded_bytes(path, kMaximumManifestBytes, bytes, error)) return false;
    SensitiveBytesWiper wipe_bytes(bytes);
    if (bytes.empty()) {
        error = "The selection manifest is empty.";
        return false;
    }
    std::unordered_map<int, std::unordered_set<std::string>> object_keys;
    bool duplicate_key = false;
    const auto parse_callback = [&object_keys, &duplicate_key](int depth, json::parse_event_t event,
                                                               json& parsed) {
        if (event == json::parse_event_t::object_start) {
            object_keys[depth].clear();
        } else if (event == json::parse_event_t::key && parsed.is_string()) {
            const auto key = parsed.get<std::string>();
            if (!object_keys[depth].insert(key).second) duplicate_key = true;
        } else if (event == json::parse_event_t::object_end) {
            object_keys.erase(depth);
        }
        return true;
    };
    const auto* chars = reinterpret_cast<const char*>(bytes.data());
    const auto size = bytes.size();
    document = json::parse(chars, chars + size, parse_callback, false, false);
    if (document.is_discarded() || duplicate_key) {
        error = duplicate_key ? "The selection manifest contains a duplicate JSON property."
                              : "The selection manifest is not valid JSON.";
        return false;
    }
    return true;
}

[[nodiscard]] std::optional<TruePdfRedactionSelectionKind> parse_kind(std::string_view value) {
    if (value == "text") return TruePdfRedactionSelectionKind::text;
    if (value == "image_region") return TruePdfRedactionSelectionKind::image_region;
    if (value == "annotation") return TruePdfRedactionSelectionKind::annotation;
    if (value == "metadata_field") return TruePdfRedactionSelectionKind::metadata_field;
    if (value == "embedded_attachment") return TruePdfRedactionSelectionKind::embedded_attachment;
    if (value == "hidden_content") return TruePdfRedactionSelectionKind::hidden_content;
    return std::nullopt;
}

[[nodiscard]] bool read_unsigned(const json& value, std::uint64_t maximum, std::uint64_t& result) {
    if (!value.is_number_integer() && !value.is_number_unsigned()) return false;
    try {
        if (value.is_number_integer() && value.get<std::int64_t>() < 0) return false;
        result = value.get<std::uint64_t>();
        return result <= maximum;
    } catch (const json::exception&) {
        return false;
    }
}

[[nodiscard]] bool read_finite_number(const json& value, double& result) {
    if (!value.is_number()) return false;
    result = value.get<double>();
    return std::isfinite(result);
}

[[nodiscard]] bool parse_selections(const json& document,
                                    std::vector<TruePdfRedactionSelection>& selections,
                                    std::string& error) {
    if (!allowed_keys(document, {"selections", "acknowledge_signature_invalidation"}) ||
        !document.contains("selections") || !document["selections"].is_array() ||
        document["selections"].empty() ||
        document["selections"].size() > kTruePdfRedactionMaximumSelections ||
        (document.contains("acknowledge_signature_invalidation") &&
         !document["acknowledge_signature_invalidation"].is_boolean())) {
        error = "The manifest requires a bounded selections array and optional signature acknowledgment.";
        return false;
    }
    for (const auto& item : document["selections"]) {
        if (!allowed_keys(item, {"id", "selector_evidence_id", "kind", "selector_value", "page_number", "region"}) ||
            !item.contains("id") || !item["id"].is_string() ||
            !item.contains("selector_evidence_id") || !item["selector_evidence_id"].is_string() ||
            !item.contains("kind") || !item["kind"].is_string() ||
            !item.contains("selector_value") || !item["selector_value"].is_string()) {
            error = "Each redaction selection requires known fields, non-sensitive IDs, a kind, and a target value.";
            return false;
        }
        const auto kind = parse_kind(item["kind"].get<std::string>());
        if (!kind) {
            error = "A redaction selection kind is unsupported.";
            return false;
        }
        TruePdfRedactionSelection selection;
        selection.id = item["id"].get<std::string>();
        selection.selector_evidence_id = item["selector_evidence_id"].get<std::string>();
        selection.kind = *kind;
        selection.selector_value = item["selector_value"].get<std::string>();
        if (item.contains("page_number")) {
            std::uint64_t page = 0U;
            if (!read_unsigned(item["page_number"], kTruePdfRedactionQpdfMaximumPages, page) || page == 0U) {
                error = "A page_number must be a positive supported page index.";
                return false;
            }
            selection.page_number = static_cast<std::uint32_t>(page);
        }
        if (item.contains("region")) {
            const auto& region = item["region"];
            if (!allowed_keys(region, {"x", "y", "width", "height"}) || region.size() != 4U) {
                error = "A redaction region requires exactly x, y, width, and height.";
                return false;
            }
            TruePdfNormalizedRegion parsed;
            if (!read_finite_number(region["x"], parsed.x) || !read_finite_number(region["y"], parsed.y) ||
                !read_finite_number(region["width"], parsed.width) ||
                !read_finite_number(region["height"], parsed.height)) {
                error = "Redaction region coordinates must be finite numbers.";
                return false;
            }
            selection.region = parsed;
        }
        selections.push_back(std::move(selection));
    }
    return true;
}

[[nodiscard]] bool read_password(const std::optional<std::filesystem::path>& path, SensitiveText& password,
                                 std::string& error) {
    if (!path.has_value()) return true;
    std::vector<std::byte> bytes;
    if (!read_bounded_bytes(*path, kMaximumPasswordBytes, bytes, error)) {
        error = "The decryption password file could not be read as a bounded regular local file.";
        return false;
    }
    std::string value(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    std::fill(bytes.begin(), bytes.end(), std::byte{});
    while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) value.pop_back();
    if (value.find('\0') != std::string::npos || value.size() > kMaximumPasswordBytes) {
        OPENSSL_cleanse(value.data(), value.size());
        error = "The decryption password file contains unsupported input.";
        return false;
    }
    password = SensitiveText(std::move(value));
    return true;
}

[[nodiscard]] bool write_new_pdf_and_verify(const std::filesystem::path& path,
                                            std::span<const std::byte> bytes, std::string& error) {
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        error = code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
                    ? "The output path already exists. Choose a new destination."
                    : "The PDF output could not be created with exclusive no-overwrite access.";
        return false;
    }
    bool succeeded = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD written = 0U;
        if (!WriteFile(file, bytes.data() + offset, amount, &written, nullptr) || written == 0U) {
            succeeded = false;
            break;
        }
        offset += written;
    }
    if (succeeded && !FlushFileBuffers(file)) succeeded = false;
    LARGE_INTEGER file_size{};
    if (succeeded && (!GetFileSizeEx(file, &file_size) || file_size.QuadPart < 0 ||
                      static_cast<std::uint64_t>(file_size.QuadPart) != bytes.size())) {
        succeeded = false;
    }
    if (succeeded && SetFilePointer(file, 0, nullptr, FILE_BEGIN) == INVALID_SET_FILE_POINTER &&
        GetLastError() != NO_ERROR) {
        succeeded = false;
    }
    std::vector<std::byte> readback;
    if (succeeded) {
        readback.resize(bytes.size());
        offset = 0U;
        while (offset < readback.size()) {
            const auto amount = static_cast<DWORD>(std::min<std::size_t>(readback.size() - offset, 1U << 20U));
            DWORD received = 0U;
            if (!ReadFile(file, readback.data() + offset, amount, &received, nullptr) || received == 0U) {
                succeeded = false;
                break;
            }
            offset += received;
        }
        if (succeeded && !std::equal(readback.begin(), readback.end(), bytes.begin(), bytes.end())) {
            succeeded = false;
        }
    }
    CloseHandle(file);
    if (!succeeded) {
        const bool removed = DeleteFileW(path.c_str()) != 0;
        error = removed ? "The new PDF failed write verification; its partial output was removed."
                        : "The new PDF failed write verification; the partial output could not be removed.";
        return false;
    }
#else
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                                  S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        error = errno == EEXIST ? "The output path already exists. Choose a new destination."
                                : "The PDF output could not be created with exclusive no-overwrite access.";
        return false;
    }
    bool succeeded = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto written = ::write(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (written <= 0) {
            succeeded = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (succeeded && ::fsync(descriptor) != 0) succeeded = false;
    struct stat file_status {};
    if (succeeded && (::fstat(descriptor, &file_status) != 0 || file_status.st_size < 0 ||
                      static_cast<std::uint64_t>(file_status.st_size) != bytes.size())) {
        succeeded = false;
    }
    std::vector<std::byte> readback;
    if (succeeded) {
        readback.resize(bytes.size());
        offset = 0U;
        while (offset < readback.size()) {
            const auto received = ::pread(descriptor, readback.data() + offset, readback.size() - offset,
                                         static_cast<off_t>(offset));
            if (received <= 0) {
                succeeded = false;
                break;
            }
            offset += static_cast<std::size_t>(received);
        }
        if (succeeded && !std::equal(readback.begin(), readback.end(), bytes.begin(), bytes.end())) {
            succeeded = false;
        }
    }
    struct stat created_status {};
    const bool have_created_identity = ::fstat(descriptor, &created_status) == 0;
    ::close(descriptor);
    if (!succeeded) {
        struct stat current_status {};
        const bool same_file = have_created_identity && ::lstat(path.c_str(), &current_status) == 0 &&
                               current_status.st_dev == created_status.st_dev &&
                               current_status.st_ino == created_status.st_ino;
        const bool removed = same_file && ::unlink(path.c_str()) == 0;
        error = removed ? "The new PDF failed write verification; its partial output was removed."
                        : "The new PDF failed write verification; the partial output could not be safely removed.";
        return false;
    }
#endif
    return true;
}

[[nodiscard]] std::filesystem::path absolute_regular_file_path(std::string_view input,
                                                                std::string_view description,
                                                                std::string& error) {
    if (input.empty() || input.size() > 16U * 1024U) {
        error = std::string(description) + " path is empty or exceeds 16 KiB.";
        return {};
    }
    try {
        auto path = std::filesystem::u8path(input.begin(), input.end());
        if (!path.is_absolute()) {
            error = std::string(description) + " path must be absolute; the application will not search PATH.";
            return {};
        }
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(path, ec);
        if (ec || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
            error = std::string(description) + " must be a regular local file, not a symbolic link.";
            return {};
        }
        return path;
    } catch (const std::exception&) {
        error = std::string(description) + " path could not be represented.";
        return {};
    }
}

[[nodiscard]] json report_to_json(const TruePdfRedactionReport& report) {
    json limitations = json::array();
    std::size_t start = 0U;
    while (start < report.limitations.size()) {
        const auto end = report.limitations.find('\n', start);
        limitations.push_back(report.limitations.substr(start, end == std::string::npos ? end : end - start));
        if (end == std::string::npos) break;
        start = end + 1U;
    }
    return json{{"schema_version", 1}, {"status", "verified"},
                {"source_sha256", report.source_sha256_hex}, {"output_sha256", report.output_sha256_hex},
                {"source_bytes", report.source_bytes}, {"output_bytes", report.output_bytes},
                {"page_count", report.page_count}, {"selection_count", report.selection_count},
                {"verified_surface_count", report.verified_surface_count},
                {"invalidated_source_signature_count", report.invalidated_source_signature_count},
                {"all_declared_surfaces_complete", report.all_declared_surfaces_complete},
                {"zero_residual_findings", report.zero_residual_findings},
                {"all_selected_content_removed", report.all_selected_content_removed},
                {"limitations", std::move(limitations)}};
}

} // namespace

void register_true_pdf_redaction_command(CLI::App* pdf_command, int& operation_exit_code) {
    auto state = std::make_shared<CommandState>();
    auto* command = pdf_command->add_subcommand(
        "redact", "Permanently remove selected PDF content and independently verify a new document.");
    command->add_option("--input", state->input_path, "Selected local PDF source.")->required();
    command->add_option("--manifest", state->manifest_path,
                        "Bounded JSON manifest containing the exact redaction selections.")->required();
    command->add_option("--output", state->output_path,
                        "New PDF output path. Existing files are never replaced.")->required();
    command->add_option("--pdfium-worker", state->pdfium_worker_path,
                        "Absolute path to the separately installed PDFium worker.")->required();
    command->add_option("--password-file", state->password_file_path,
                        "Optional local file containing the PDF decryption password; never printed.");
    command->add_flag("--acknowledge-signature-invalidation", state->acknowledge_signature_invalidation,
                      "Acknowledge that modifying a signed PDF invalidates its digital signatures.");
    command->add_flag("--json", state->json_output, "Write a privacy-safe verification report as JSON.");
    command->callback([state, &operation_exit_code] {
        std::string error;
        const auto source_path = absolute_regular_file_path(state->input_path, "PDF input", error);
        if (!error.empty()) {
            fail(error, operation_exit_code);
            return;
        }
        const auto manifest_path = absolute_regular_file_path(state->manifest_path, "Selection manifest", error);
        if (!error.empty()) {
            fail(error, operation_exit_code);
            return;
        }
        const auto worker_path = absolute_regular_file_path(state->pdfium_worker_path, "PDFium worker", error);
        if (!error.empty()) {
            fail(error, operation_exit_code);
            return;
        }
        std::filesystem::path output_path;
        try {
            output_path = std::filesystem::u8path(state->output_path);
            if (state->output_path.empty() || state->output_path.size() > 16U * 1024U ||
                !output_path.is_absolute()) {
                fail("The output path must be an absolute path no longer than 16 KiB.", operation_exit_code);
                return;
            }
        } catch (const std::exception&) {
            fail("The output path could not be represented.", operation_exit_code);
            return;
        }

        json manifest;
        if (!read_manifest(manifest_path, manifest, error)) {
            fail(error, operation_exit_code);
            return;
        }
        ManifestTargetWiper wipe_manifest_targets(manifest);
        std::vector<TruePdfRedactionSelection> selections;
        if (!parse_selections(manifest, selections, error)) {
            fail(error, operation_exit_code);
            return;
        }
        SelectionTargetWiper wipe_selection_values(selections);
        SensitiveText password;
        std::optional<std::filesystem::path> password_path;
        try {
            if (!state->password_file_path.empty()) {
                password_path = std::filesystem::u8path(state->password_file_path);
            }
        } catch (const std::exception&) {
            fail("The decryption password path could not be represented.", operation_exit_code);
            return;
        }
        if (!read_password(password_path, password, error)) {
            fail(error, operation_exit_code);
            return;
        }

        std::vector<std::byte> source_bytes;
        SensitiveBytesWiper wipe_source_bytes(source_bytes);
        if (!read_bounded_bytes(source_path, kTruePdfRedactionQpdfMaximumInputBytes, source_bytes, error)) {
            fail(error, operation_exit_code);
            return;
        }
        auto private_root = nudglet::platform::ensure_user_application_directory(
            nudglet::platform::ApplicationDirectoryKind::cache);
        if (const auto* directory_error = std::get_if<nudglet::OperationError>(&private_root)) {
            fail(directory_error->message, operation_exit_code);
            return;
        }

        TruePdfRedactionQpdfBackendOptions backend_options;
        backend_options.decryption_password = password.value();
        SensitiveStringWiper wipe_backend_password(backend_options.decryption_password);
        backend_options.private_temporary_root =
            std::get<std::filesystem::path>(std::move(private_root));
        backend_options.pdfium.executable = worker_path;

        auto inspection = inspect_true_pdf_redaction_pdf(source_bytes, backend_options);
        if (const auto* inspection_error = std::get_if<nudglet::OperationError>(&inspection)) {
            fail(inspection_error->message, operation_exit_code);
            return;
        }
        auto request_manifest = std::get<TruePdfRedactionPdfInspection>(std::move(inspection));
        TruePdfRedactionRequest request;
        request.source_pdf_bytes = source_bytes;
        request.source_facts = std::move(request_manifest.source_facts);
        request.selections = std::move(selections);
        SelectionTargetWiper wipe_request_values(request.selections);

        TruePdfRedactionOptions redaction_options;
        redaction_options.acknowledge_signature_invalidation =
            state->acknowledge_signature_invalidation ||
            (manifest.contains("acknowledge_signature_invalidation") &&
             manifest["acknowledge_signature_invalidation"].get<bool>());
        std::stop_source cancellation;
        SignalCancellation signal_cancellation(cancellation);
        auto result = redact_pdf_true_with_qpdf(request, backend_options, redaction_options,
                                                cancellation.get_token());
        if (const auto* operation_error = std::get_if<nudglet::OperationError>(&result)) {
            fail(operation_error->message, operation_exit_code);
            return;
        }
        const auto& report = std::get<TruePdfRedactionReport>(result);
        if (!write_new_pdf_and_verify(output_path, report.redacted_pdf_bytes, error)) {
            fail(error, operation_exit_code);
            return;
        }
        if (state->json_output) {
            std::cout << report_to_json(report).dump(2) << '\n';
        } else {
            std::cout << "PDF redaction verified. Output bytes: " << report.output_bytes
                      << "; pages: " << report.page_count << "; selections: " << report.selection_count
                      << "; signatures invalidated: " << report.invalidated_source_signature_count << ".\n";
            std::cout << "Limitations:\n" << report.limitations << '\n';
        }
    });
}
