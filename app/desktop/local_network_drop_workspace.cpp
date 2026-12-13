// SPDX-License-Identifier: GPL-3.0-only
#include "local_network_drop_workspace.h"
#include "local_network_drop_address_discovery.h"

#include "nudglet/diagnostics/cross_device_handoff.h"
#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/local_network_drop.h"
#include "nudglet/diagnostics/local_drop_camera_scanner.h"
#include "nudglet/diagnostics/local_network_drop_handoff_adapter.h"
#include "nudglet/diagnostics/local_network_drop_handoff_receiver.h"
#include "nudglet/diagnostics/private_file_local_drop_staging_sink.h"
#include "nudglet/diagnostics/qr_barcode_payload_builder.h"
#include "nudglet/diagnostics/universal_code_reader.h"
#include "nudglet/platform/local_drop_transport.h"
#include "nudglet/platform/local_camera_frame_source.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_File_Chooser.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_RGB_Image.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

using namespace std::chrono_literals;
using nudglet::diagnostics::CrossDeviceHandoffFile;
using nudglet::diagnostics::CrossDeviceHandoffManifest;
using nudglet::diagnostics::CrossDeviceHandoffPayload;
using nudglet::diagnostics::CrossDeviceHandoffPrivacy;
using nudglet::diagnostics::CrossDeviceHandoffSelection;
using nudglet::diagnostics::LocalDropBytes;
using nudglet::diagnostics::LocalDropHandoffChannel;
using nudglet::diagnostics::LocalDropHandoffChannelProvider;
using nudglet::diagnostics::LocalDropManifest;
using nudglet::diagnostics::LocalDropPeerConfirmation;
using nudglet::diagnostics::NativeLocalDropListener;
using nudglet::diagnostics::NativeLocalDropRecordTransport;
using nudglet::diagnostics::PrivateFileLocalDropStagingSink;

constexpr std::size_t kMaximumSelectedFiles = 32U;
constexpr std::uint64_t kMaximumFileBytes = 64ULL << 20U;
constexpr std::uint64_t kMaximumTotalBytes = 128ULL << 20U;
constexpr std::size_t kSourceReadChunkBytes = 64U << 10U;
constexpr std::chrono::seconds kInvitationLifetime{120};
constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPromptBytes = 24U << 10U;
constexpr std::size_t kMaximumInvitationBytes = nudglet::diagnostics::kLocalDropMaximumQrPayloadBytes;

enum class PromptKind { none, peer_confirmation, receive_offer };

struct PromptSnapshot {
    PromptKind kind{PromptKind::none};
    std::uint64_t id{};
    std::string text;
};

class ConsentBroker final {
public:
    [[nodiscard]] bool request(PromptKind kind, std::string text, std::uint64_t id,
                               std::chrono::system_clock::time_point deadline,
                               std::stop_token cancellation) {
        std::unique_lock lock(mutex_);
        pending_ = PromptSnapshot{kind, id, std::move(text)};
        response_.reset();
        condition_.notify_all();
        while (!cancellation.stop_requested() && std::chrono::system_clock::now() < deadline && !response_) {
            condition_.wait_for(lock, 150ms);
        }
        const bool accepted = !cancellation.stop_requested() && std::chrono::system_clock::now() < deadline &&
                              response_.value_or(false);
        pending_ = {};
        response_.reset();
        condition_.notify_all();
        return accepted;
    }

    [[nodiscard]] PromptSnapshot snapshot() const {
        std::lock_guard lock(mutex_);
        return pending_;
    }

    void answer(std::uint64_t id, bool accept) {
        std::lock_guard lock(mutex_);
        if (pending_.kind == PromptKind::none || pending_.id != id) return;
        response_ = accept;
        condition_.notify_all();
    }

    void cancel() {
        std::lock_guard lock(mutex_);
        response_ = false;
        condition_.notify_all();
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    PromptSnapshot pending_;
    std::optional<bool> response_;
};

struct InvitationQr {
    std::uint32_t width{};
    std::uint32_t height{};
    std::vector<unsigned char> rgb;
};

struct SharedRunState {
    mutable std::mutex mutex;
    ConsentBroker consent;
    bool busy{};
    bool completion_ready{};
    std::string status{"Host an invitation or join a peer to transfer selected files."};
    std::string host_invitation;
    std::string decoded_invitation;
    std::shared_ptr<InvitationQr> qr;
    std::chrono::system_clock::time_point invitation_expires{};
    std::uint64_t prompt_sequence{};
};

struct SelectedFile {
    std::filesystem::path path;
    std::string safe_name;
    std::uint64_t displayed_size{};
};

struct FileReadResult {
    std::optional<nudglet::OperationErrorCode> error;
    std::vector<std::uint8_t> bytes;

    FileReadResult() = default;
    FileReadResult(std::optional<nudglet::OperationErrorCode> result_error,
                   std::vector<std::uint8_t> result_bytes)
        : error(result_error), bytes(std::move(result_bytes)) {}
    FileReadResult(FileReadResult&&) noexcept = default;
    FileReadResult& operator=(FileReadResult&&) noexcept = default;
    FileReadResult(const FileReadResult&) = delete;
    FileReadResult& operator=(const FileReadResult&) = delete;
    ~FileReadResult() { std::fill(bytes.begin(), bytes.end(), 0U); }
};

[[nodiscard]] std::string path_utf8(const std::filesystem::path& path) {
    const auto encoded = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(encoded.data()), encoded.size());
}

[[nodiscard]] std::string safe_display(std::string_view text) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string display;
    display.reserve(text.size());
    for (const char character : text) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x20U || byte == 0x7fU || byte == '@') {
            display.append("\\x");
            display.push_back(hex[byte >> 4U]);
            display.push_back(hex[byte & 0x0fU]);
        } else {
            display.push_back(character);
        }
    }
    return display;
}

[[nodiscard]] std::string clipped(std::string value, std::size_t maximum_bytes) {
    if (value.size() <= maximum_bytes) return value;
    static constexpr std::string_view marker = "\n[The display reached its size limit.]";
    const std::size_t limit = maximum_bytes > marker.size() ? maximum_bytes - marker.size() : 0U;
    value.resize(limit);
    value.append(marker);
    return value;
}

void wipe_string(std::string& value) noexcept {
    std::fill(value.begin(), value.end(), '\0');
    value.clear();
}

[[nodiscard]] bool send_record_fully(NativeLocalDropRecordTransport& transport,
                                     std::span<const std::uint8_t> record,
                                     std::stop_token cancellation) {
    if (record.empty() || record.size() > nudglet::diagnostics::kLocalDropMaximumEncryptedRecordBytes ||
        cancellation.stop_requested()) {
        return false;
    }
    auto sent = transport.send_record(record, cancellation);
    if (std::holds_alternative<nudglet::OperationError>(sent)) return false;
    return std::get<std::size_t>(sent) == record.size();
}

[[nodiscard]] std::string result_message(const nudglet::OperationError& error) {
    // Error messages from the protocol are intentionally bounded and contain no payload bytes.
    return clipped(error.message, 700U);
}

[[nodiscard]] std::string format_confirmation_prompt(const LocalDropPeerConfirmation& peer,
                                                       bool local_is_host) {
    std::string prompt = local_is_host ? "A peer wants to pair with this device.\n\n" :
                                         "Confirm the device named in the invitation.\n\n";
    prompt.append("Peer: ").append(safe_display(peer.device_name));
    prompt.append("\nSafety code: ").append(safe_display(peer.confirmation_code));
    prompt.append("\n\nCompare all six digits with the other device in person. Confirm only if both codes match and you intended to pair. This code authenticates the temporary encrypted session.");
    return clipped(std::move(prompt), kMaximumPromptBytes);
}

[[nodiscard]] std::string offer_prompt(const nudglet::diagnostics::LocalDropHandoffOffer& offer,
                                       std::string& rejection_reason) {
    rejection_reason.clear();
    if (offer.payloads.empty() || offer.payloads.size() > kMaximumSelectedFiles) {
        rejection_reason = "This peer offered more files than the desktop transfer limit.";
        return rejection_reason;
    }
    std::uint64_t total{};
    for (const auto& item : offer.payloads) {
        if (item.payload_kind != LocalDropManifest::PayloadKind::file ||
            item.total_bytes > kMaximumFileBytes || item.total_bytes > kMaximumTotalBytes - total) {
            rejection_reason = "This peer's offer exceeds the desktop file or total-size limit.";
            return rejection_reason;
        }
        total += item.total_bytes;
    }

    std::string prompt = "The paired device is offering these files. No file bytes are accepted until you accept this list.\n\n";
    for (std::size_t index = 0U; index < offer.payloads.size(); ++index) {
        const auto& item = offer.payloads[index];
        prompt.append(std::to_string(index + 1U)).append(". ")
            .append(safe_display(item.display_name)).append(" — ")
            .append(std::to_string(item.total_bytes)).append(" bytes\n");
    }
    prompt.append("\nTotal: ").append(std::to_string(total));
    prompt.append(" bytes\nSaving to the folder selected above. Existing files will not be replaced. Received bytes are integrity checked before publication.");
    return clipped(std::move(prompt), kMaximumPromptBytes);
}

class ScopedDeadlineCancellation final {
public:
    ScopedDeadlineCancellation(std::stop_token parent, std::chrono::system_clock::time_point deadline)
        : parent_callback_(parent, std::function<void()>([this] { source_.request_stop(); })),
          timer_([this, deadline](std::stop_token timer_token) {
              std::mutex wait_mutex;
              std::condition_variable_any wait_condition;
              std::unique_lock wait_lock(wait_mutex);
              wait_condition.wait_until(wait_lock, timer_token, deadline, [] { return false; });
              if (!timer_token.stop_requested()) source_.request_stop();
          }) {}

    ~ScopedDeadlineCancellation() { timer_.request_stop(); }
    ScopedDeadlineCancellation(const ScopedDeadlineCancellation&) = delete;
    ScopedDeadlineCancellation& operator=(const ScopedDeadlineCancellation&) = delete;

    [[nodiscard]] std::stop_token token() const noexcept { return source_.get_token(); }

private:
    std::stop_source source_;
    std::stop_callback<std::function<void()>> parent_callback_;
    std::jthread timer_;
};

[[nodiscard]] FileReadResult read_selected_file(const std::filesystem::path& path,
                                                std::uint64_t maximum_bytes,
                                                std::stop_token cancellation) {
    if (cancellation.stop_requested()) return {nudglet::OperationErrorCode::cancelled, {}};
    std::error_code filesystem_error;
    const auto absolute = std::filesystem::absolute(path, filesystem_error).lexically_normal();
    if (filesystem_error || !absolute.is_absolute()) return {nudglet::OperationErrorCode::invalid_input, {}};
    std::filesystem::path component;
    for (const auto& part : absolute) {
        component /= part;
        const auto status = std::filesystem::symlink_status(component, filesystem_error);
        if (filesystem_error || std::filesystem::is_symlink(status))
            return {nudglet::OperationErrorCode::unsupported, {}};
    }

    FileReadResult result;
#if defined(_WIN32)
    const auto root = absolute.root_path();
    if (!root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE)
        return {nudglet::OperationErrorCode::unsupported, {}};
    HANDLE handle = CreateFileW(absolute.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT |
                                    FILE_FLAG_SEQUENTIAL_SCAN,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) return {nudglet::OperationErrorCode::io_error, {}};
    struct HandleGuard { HANDLE value; ~HandleGuard() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); } } guard{handle};
    BY_HANDLE_FILE_INFORMATION initial{};
    if (GetFileType(handle) != FILE_TYPE_DISK || GetFileInformationByHandle(handle, &initial) == 0 ||
        (initial.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0U)
        return {nudglet::OperationErrorCode::unsupported, {}};
    const std::uint64_t size = (static_cast<std::uint64_t>(initial.nFileSizeHigh) << 32U) |
                               static_cast<std::uint64_t>(initial.nFileSizeLow);
    if (size > maximum_bytes || size > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
        return {nudglet::OperationErrorCode::invalid_input, {}};
    result.bytes.resize(static_cast<std::size_t>(size));
    std::size_t offset{};
    while (offset < result.bytes.size()) {
        if (cancellation.stop_requested()) return {nudglet::OperationErrorCode::cancelled, {}};
        const DWORD wanted = static_cast<DWORD>(std::min<std::size_t>(result.bytes.size() - offset, kSourceReadChunkBytes));
        DWORD received{};
        if (ReadFile(handle, result.bytes.data() + offset, wanted, &received, nullptr) == 0 || received == 0U)
            return {nudglet::OperationErrorCode::io_error, {}};
        offset += static_cast<std::size_t>(received);
    }
    unsigned char extra{};
    DWORD extra_read{};
    if (ReadFile(handle, &extra, 1U, &extra_read, nullptr) == 0 || extra_read != 0U)
        return {nudglet::OperationErrorCode::io_error, {}};
    BY_HANDLE_FILE_INFORMATION final{};
    if (GetFileInformationByHandle(handle, &final) == 0 || final.nFileSizeHigh != initial.nFileSizeHigh ||
        final.nFileSizeLow != initial.nFileSizeLow ||
        CompareFileTime(&initial.ftLastWriteTime, &final.ftLastWriteTime) != 0)
        return {nudglet::OperationErrorCode::io_error, {}};
#else
    int flags = O_RDONLY | O_NONBLOCK;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(absolute.c_str(), flags);
    if (descriptor < 0) return {errno == ELOOP ? nudglet::OperationErrorCode::unsupported :
                                                  nudglet::OperationErrorCode::io_error, {}};
    struct DescriptorGuard { int value; ~DescriptorGuard() { if (value >= 0) ::close(value); } } guard{descriptor};
    struct stat initial{};
    if (::fstat(descriptor, &initial) != 0 || !S_ISREG(initial.st_mode) || initial.st_size < 0 ||
        static_cast<std::uint64_t>(initial.st_size) > maximum_bytes ||
        static_cast<std::uint64_t>(initial.st_size) > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
        return {nudglet::OperationErrorCode::invalid_input, {}};
    result.bytes.resize(static_cast<std::size_t>(initial.st_size));
    std::size_t offset{};
    while (offset < result.bytes.size()) {
        if (cancellation.stop_requested()) return {nudglet::OperationErrorCode::cancelled, {}};
        const auto wanted = std::min(result.bytes.size() - offset, kSourceReadChunkBytes);
        const ssize_t received = ::read(descriptor, result.bytes.data() + offset, wanted);
        if (received < 0) {
            if (errno == EINTR) continue;
            return {nudglet::OperationErrorCode::io_error, {}};
        }
        if (received == 0) return {nudglet::OperationErrorCode::io_error, {}};
        offset += static_cast<std::size_t>(received);
    }
    unsigned char extra{};
    ssize_t extra_read{};
    do { extra_read = ::read(descriptor, &extra, 1U); } while (extra_read < 0 && errno == EINTR);
    if (extra_read != 0) return {nudglet::OperationErrorCode::io_error, {}};
    struct stat final{};
    if (::fstat(descriptor, &final) != 0 || final.st_size != initial.st_size ||
        final.st_mtime != initial.st_mtime || final.st_ctime != initial.st_ctime)
        return {nudglet::OperationErrorCode::io_error, {}};
#if defined(__APPLE__)
    if (final.st_mtimespec.tv_nsec != initial.st_mtimespec.tv_nsec ||
        final.st_ctimespec.tv_nsec != initial.st_ctimespec.tv_nsec)
        return {nudglet::OperationErrorCode::io_error, {}};
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    if (final.st_mtim.tv_nsec != initial.st_mtim.tv_nsec ||
        final.st_ctim.tv_nsec != initial.st_ctim.tv_nsec)
        return {nudglet::OperationErrorCode::io_error, {}};
#endif
#endif
    return result;
}

void wipe_payload_bytes(std::vector<CrossDeviceHandoffPayload>& payloads) noexcept {
    for (auto& payload : payloads) {
        if (auto* file = std::get_if<CrossDeviceHandoffFile>(&payload.content)) {
            std::fill(file->bytes.begin(), file->bytes.end(), 0U);
            file->bytes.clear();
        }
    }
}

struct PayloadWiper {
    std::vector<CrossDeviceHandoffPayload>& payloads;
    ~PayloadWiper() { wipe_payload_bytes(payloads); }
};

struct StringWiper {
    std::string& value;
    ~StringWiper() { wipe_string(value); }
};

[[nodiscard]] std::shared_ptr<InvitationQr> build_invitation_qr(std::string_view payload,
                                                                std::stop_token cancellation,
                                                                std::string& error) {
    using namespace nudglet::diagnostics;
    CodeBuildRequest request{PlainTextCodePayload{std::string(payload)}, CodeSymbology::qr_code,
                             QrErrorCorrection::quartile};
    CodeBuilderOptions options;
    options.maximum_payload_bytes = kMaximumInvitationBytes;
    options.maximum_pixels_per_symbol = 1U << 20U;
    auto built = build_code(request, options, cancellation);
    if (const auto* failure = std::get_if<nudglet::OperationError>(&built)) {
        error = result_message(*failure);
        return {};
    }
    auto artifact = std::get<CodeBuilderArtifact>(std::move(built));
    const std::size_t pixels = static_cast<std::size_t>(artifact.width) * artifact.height;
    if (!artifact.decode_verified || artifact.width == 0U || artifact.height == 0U ||
        pixels > options.maximum_pixels_per_symbol || artifact.luminance_pixels.size() != pixels ||
        pixels > std::numeric_limits<std::size_t>::max() / 3U) {
        error = "The local QR code could not be verified for display.";
        return {};
    }
    auto image = std::make_shared<InvitationQr>();
    image->width = artifact.width;
    image->height = artifact.height;
    image->rgb.resize(pixels * 3U);
    for (std::size_t index = 0U; index < pixels; ++index) {
        const auto value = artifact.luminance_pixels[index];
        image->rgb[index * 3U] = value;
        image->rgb[index * 3U + 1U] = value;
        image->rgb[index * 3U + 2U] = value;
    }
    return image;
}

class JoinChannel final : public LocalDropHandoffChannel {
public:
    JoinChannel(std::unique_ptr<nudglet::diagnostics::SecureLocalDropSession> session,
                std::unique_ptr<NativeLocalDropRecordTransport> transport)
        : session_(std::move(session)), transport_(std::move(transport)) {}

    nudglet::diagnostics::SecureLocalDropSession& secure_session() noexcept override { return *session_; }
    NativeLocalDropRecordTransport& record_transport() noexcept override { return *transport_; }

private:
    std::unique_ptr<nudglet::diagnostics::SecureLocalDropSession> session_;
    std::unique_ptr<NativeLocalDropRecordTransport> transport_;
};

class DesktopJoinProvider final : public LocalDropHandoffChannelProvider {
public:
    DesktopJoinProvider(std::shared_ptr<SharedRunState> state, std::string invitation, std::string device_name)
        : state_(std::move(state)), invitation_(std::move(invitation)), device_name_(std::move(device_name)) {}
    ~DesktopJoinProvider() override { wipe_string(invitation_); }

    nudglet::OperationResult<std::unique_ptr<LocalDropHandoffChannel>> open_paired_channel(
        const CrossDeviceHandoffManifest&, const CrossDeviceHandoffSelection&,
        std::stop_token cancellation) override {
        using namespace nudglet::diagnostics;
        auto pairing_result = LocalDropJoinPairing::begin(invitation_, device_name_);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&pairing_result)) return *failure;
        auto pairing = std::get<std::unique_ptr<LocalDropJoinPairing>>(std::move(pairing_result));
        ScopedDeadlineCancellation invitation_deadline(cancellation, pairing->expires_at());
        const auto token = invitation_deadline.token();
        if (token.stop_requested()) return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                                                   "The pairing invitation expired or was cancelled."};

        auto factory = nudglet::platform::make_native_local_drop_transport_factory();
        if (!factory) return nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                                                     "The native local-network transport is unavailable."};
        auto connected = factory->connect(pairing->host_numeric_address(), pairing->host_port(), pairing->expires_at(), token);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&connected)) return *failure;
        auto transport = std::get<std::unique_ptr<NativeLocalDropRecordTransport>>(std::move(connected));
        if (!transport) return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                                       "The native connection was not created."};
        const auto request = pairing->request_record();
        if (!send_record_fully(*transport, request, token)) {
            transport->close();
            return nudglet::OperationError{token.stop_requested() ? nudglet::OperationErrorCode::cancelled :
                                                                    nudglet::OperationErrorCode::io_error,
                                           "The pairing request could not be delivered."};
        }
        auto approval_record = transport->receive_record(kLocalDropMaximumPairingRecordBytes, token);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&approval_record)) {
            transport->close();
            return *failure;
        }
        auto peer_result = pairing->receive_approval(std::get<LocalDropBytes>(approval_record));
        if (const auto* failure = std::get_if<nudglet::OperationError>(&peer_result)) {
            transport->close();
            return *failure;
        }
        const auto peer = std::get<LocalDropPeerConfirmation>(std::move(peer_result));
        std::uint64_t prompt_id{};
        {
            std::lock_guard lock(state_->mutex);
            prompt_id = ++state_->prompt_sequence;
        }
        const bool accepted = state_->consent.request(PromptKind::peer_confirmation,
                                                       format_confirmation_prompt(peer, false), prompt_id,
                                                       pairing->expires_at(), token);
        auto commit = pairing->confirm_peer(pairing->confirmation_code(), accepted);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&commit)) {
            transport->close();
            return *failure;
        }
        const auto& commit_record = std::get<LocalDropBytes>(commit);
        if (!send_record_fully(*transport, commit_record, token)) {
            transport->close();
            return nudglet::OperationError{token.stop_requested() ? nudglet::OperationErrorCode::cancelled :
                                                                    nudglet::OperationErrorCode::io_error,
                                           "The pairing confirmation could not be delivered."};
        }
        if (!accepted) {
            transport->close();
            return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                           "The pairing was declined on this device."};
        }
        auto marked = pairing->mark_commit_sent();
        if (std::holds_alternative<nudglet::OperationError>(marked)) {
            transport->close();
            return std::get<nudglet::OperationError>(std::move(marked));
        }
        auto acknowledgement = transport->receive_record(kLocalDropMaximumPairingRecordBytes, token);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&acknowledgement)) {
            transport->close();
            return *failure;
        }
        auto session_result = pairing->receive_acknowledgement(std::get<LocalDropBytes>(acknowledgement));
        if (const auto* failure = std::get_if<nudglet::OperationError>(&session_result)) {
            transport->close();
            return *failure;
        }
        auto session = std::get<std::unique_ptr<SecureLocalDropSession>>(std::move(session_result));
        if (!session || !session->paired_peer_verified() || !session->peer_explicitly_confirmed() ||
            !session->encrypted_transport()) {
            transport->close();
            if (session) session->cancel();
            return nudglet::OperationError{nudglet::OperationErrorCode::permission_denied,
                                           "The pairing did not establish a confirmed encrypted session."};
        }
        return std::unique_ptr<LocalDropHandoffChannel>(new JoinChannel(std::move(session), std::move(transport)));
    }

private:
    std::shared_ptr<SharedRunState> state_;
    std::string invitation_;
    std::string device_name_;
};

[[nodiscard]] std::string selected_paths_summary(const std::vector<SelectedFile>& files) {
    std::string summary;
    for (std::size_t index = 0U; index < files.size(); ++index) {
        summary.append(std::to_string(index + 1U)).append(". ")
            .append(safe_display(files[index].safe_name)).append("\n");
    }
    return summary;
}

void make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 20, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(12);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 34, label);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_path(Fl_Native_File_Chooser::Type type,
                                                                const char* title,
                                                                bool multiple = false) {
    Fl_Native_File_Chooser chooser;
    chooser.title(title);
    chooser.type(multiple ? Fl_Native_File_Chooser::BROWSE_MULTI_FILE : type);
    chooser.options(Fl_Native_File_Chooser::NO_OPTIONS);
    const int result = chooser.show();
    if (result != 0 || chooser.count() == 0) return std::nullopt;
    return std::filesystem::u8path(chooser.filename());
}

} // namespace

class LocalNetworkDropWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs), state_(std::make_shared<SharedRunState>()) {
        build_page();
        schedule_poll();
    }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        state_->consent.cancel();
        if (worker_.joinable()) {
            worker_.request_stop();
            state_->consent.cancel();
            worker_.join();
        }
        if (qr_image_) qr_view_->image(nullptr);
        parent_tabs_->remove(page_);
        delete page_;
    }

private:
    enum class Action { start_host, cancel, copy_invite, choose_destination, add_files, remove_file,
                        clear_files, send_files, scan_qr, confirm_prompt, decline_prompt,
                        refresh_addresses, select_address, scan_camera };
    struct ActionContext { void* owner{}; Action action{}; };

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_scheduled_ = false;
        self->poll_state();
        self->schedule_poll();
    }

    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int margin = 18;
        const int full = std::max(220, width - 2 * margin);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Local Network Drop");
        page_->begin();

        auto* intro = new Fl_Box(x + margin, y + 16, full, 44,
            "One desktop hosts to receive; the sending desktop joins its short-lived QR invitation. Reverse those roles to send the other way. Both devices compare a six-digit safety code, and the receiver accepts the exact file list before content is sent.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        const int lower_reserved = 186;
        const int mode_y = y + 70;
        const int mode_h = std::max(330, height - lower_reserved - 78);
        mode_tabs_ = new Fl_Tabs(x + margin, mode_y, full, mode_h);
        mode_tabs_->begin();
        build_host_page(x + margin, mode_y + 25, full, mode_h - 25);
        build_send_page(x + margin, mode_y + 25, full, mode_h - 25);
        mode_tabs_->end();

        const int footer_y = y + height - lower_reserved + 2;
        status_ = new Fl_Box(x + margin, footer_y, full - 106, 30,
                             "Choose Host or Send. Files remain local until transfer consent is confirmed.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);
        cancel_button_ = make_button(x + width - margin - 96, footer_y, 96, "Cancel transfer");
        bind(cancel_button_, Action::cancel, 10U);
        cancel_button_->deactivate();

        prompt_view_ = new Fl_Multiline_Input(x + margin, footer_y + 32, full - 226, 80, "Confirmation");
        prompt_view_->readonly(1);
        prompt_view_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        prompt_view_->hide();
        confirm_button_ = make_button(x + width - margin - 204, footer_y + 32, 100, "Confirm", true);
        bind(confirm_button_, Action::confirm_prompt, 0U);
        decline_button_ = make_button(x + width - margin - 96, footer_y + 32, 96, "Decline");
        bind(decline_button_, Action::decline_prompt, 1U);
        confirm_button_->hide();
        decline_button_->hide();

        auto* privacy = new Fl_Box(x + margin, footer_y + 116, full, std::max(24, y + height - (footer_y + 116) - 4),
            "Privacy and limits: no cloud relay, browser, DNS, or proxy. The transport accepts numeric RFC 1918 IPv4, IPv6 ULA, or scoped IPv6 link-local addresses; discovery ranks those local candidates, and the address field remains editable as an override. Interface enumeration failure leaves manual entry available. Firewall policy can still block connections. Link-local scope numbers may differ between devices, so prefer IPv4 RFC 1918 or IPv6 ULA when possible. QR invitations are one-use bearer secrets that expire after two minutes. The recipient sees selected file names, sizes, and hashes in an encrypted offer before content; source paths are never transmitted. A selected source on a mounted network share may still be read locally. Received files are verified, saved without overwriting, and never opened or executed automatically.");
        privacy->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        privacy->labelsize(11);

        page_->end();
        parent_tabs_->end();
        refresh_host_addresses();
    }

    void build_host_page(int x, int y, int width, int height) {
        host_page_ = new Fl_Group(x, y, width, height, "Host / Receive");
        host_page_->begin();
        const int margin = 14;
        const int label_w = 138;
        const int control_x = x + margin + label_w;
        const int action_w = 92;
        const int control_w = std::max(120, width - margin * 2 - label_w - action_w - 10);
        const int y0 = y + 12;

        make_caption(x + margin, y0, label_w, "Interface address");
        host_address_ = new Fl_Input(control_x, y0 - 2, control_w, 28);
        host_address_->maximum_size(static_cast<int>(nudglet::diagnostics::kLocalDropMaximumEndpointBytes));
        host_address_->tooltip("This field remains editable as an explicit override. Discovery lists only up, non-loopback private numeric addresses.");
        host_address_->when(FL_WHEN_CHANGED);
        host_address_->callback(address_input_changed, this);
        refresh_address_button_ = make_button(control_x + control_w + 10, y0 - 2, action_w, "Refresh IPs");
        refresh_address_button_->tooltip("Enumerate local interfaces again. An address you typed remains unchanged.");
        bind(refresh_address_button_, Action::refresh_addresses, 11U);

        host_address_choice_ = new Fl_Choice(control_x, y0 + 30, control_w + action_w + 10, 26,
                                             "Available local addresses");
        host_address_choice_->tooltip("Ranked candidates: private IPv4 first, IPv6 ULA second, scoped IPv6 link-local third. No name lookup is used.");
        bind(host_address_choice_, Action::select_address, 12U);

        make_caption(x + margin, y0 + 68, label_w, "Device name");
        host_device_name_ = new Fl_Input(control_x, y0 + 66, control_w, 28);
        host_device_name_->maximum_size(static_cast<int>(nudglet::diagnostics::kLocalDropMaximumDeviceNameBytes));
        host_device_name_->value("Nudglet Desktop");

        make_caption(x + margin, y0 + 106, label_w, "Save received files to");
        receive_directory_ = new Fl_Input(control_x, y0 + 104, control_w, 28);
        receive_directory_->maximum_size(16'384);
        receive_directory_->tooltip("An existing local folder. Files publish only after full SHA-256 verification; existing names are never replaced.");
        destination_button_ = make_button(control_x + control_w + 10, y0 + 102, action_w, "Browse…");
        bind(destination_button_, Action::choose_destination, 2U);

        start_host_button_ = make_button(x + margin, y0 + 144, 124, "Start 2-minute invite", true);
        bind(start_host_button_, Action::start_host, 3U);
        copy_invite_button_ = make_button(x + margin + 134, y0 + 144, 112, "Copy invite text");
        bind(copy_invite_button_, Action::copy_invite, 4U);
        copy_invite_button_->deactivate();

        auto* qr_caption = new Fl_Box(x + margin, y0 + 188, width - margin * 2, 22,
                                      "One-use pairing QR — share only with the intended peer");
        qr_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        qr_caption->labelfont(FL_HELVETICA_BOLD);
        qr_caption->labelsize(12);
        const int qr_size = std::max(120, std::min(220, height - 256));
        qr_view_ = new Fl_Box(x + margin, y0 + 212, qr_size, qr_size);
        qr_view_->box(FL_DOWN_BOX);
        qr_view_->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
        qr_status_ = new Fl_Box(x + margin + qr_size + 16, y0 + 214,
            std::max(100, width - margin * 2 - qr_size - 16), qr_size - 8,
            "The QR invitation is created locally after the native listener binds to the chosen interface.");
        qr_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        qr_status_->labelsize(12);
        host_page_->end();
    }

    static void address_input_changed(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->host_address_ == nullptr) return;
        const std::string current = self->input_value(self->host_address_);
        if (!self->automatically_selected_address_.empty() && current != self->automatically_selected_address_)
            self->automatically_selected_address_.clear();
    }

    void refresh_host_addresses() {
        if (host_address_ == nullptr || host_address_choice_ == nullptr) return;
        const std::string current = input_value(host_address_);
        const bool may_replace_automatic = current.empty() ||
            (!automatically_selected_address_.empty() && current == automatically_selected_address_);
        const auto report = discover_local_drop_host_addresses();
        host_address_candidates_ = report.addresses;
        host_address_choice_->clear();

        for (const auto& address : host_address_candidates_) {
            const char* family = address.family == LocalDropHostAddressFamily::ipv4 ? "IPv4" :
                address.family == LocalDropHostAddressFamily::ipv6_unique_local ? "IPv6 ULA" : "IPv6 link-local";
            std::string label(family);
            label.append(" | ").append(address.interface_name).append(" | ").append(address.numeric_address);
            host_address_choice_->add(label.c_str());
        }

        if (host_address_candidates_.empty()) {
            host_address_choice_->add(report.state == LocalDropAddressDiscoveryState::enumeration_unavailable ?
                "Interface discovery unavailable; enter an address manually" :
                "No usable private interface found; enter an address manually");
            host_address_choice_->deactivate();
            host_address_choice_->value(0);
            if (may_replace_automatic) {
                host_address_->value("");
                automatically_selected_address_.clear();
            }
            return;
        }

        host_address_choice_->activate();
        int selected = -1;
        for (std::size_t index = 0U; index < host_address_candidates_.size(); ++index) {
            if (host_address_candidates_[index].numeric_address == current) {
                selected = static_cast<int>(index);
                break;
            }
        }
        if (selected < 0 && may_replace_automatic) selected = 0;
        host_address_choice_->value(selected);
        if (may_replace_automatic) {
            const auto& preferred = host_address_candidates_.front().numeric_address;
            host_address_->value(preferred.c_str());
            automatically_selected_address_ = preferred;
        }
    }

    void select_host_address() {
        if (host_address_choice_ == nullptr || host_address_choice_->value() < 0) return;
        const auto index = static_cast<std::size_t>(host_address_choice_->value());
        if (index >= host_address_candidates_.size()) return;
        const auto& address = host_address_candidates_[index].numeric_address;
        host_address_->value(address.c_str());
        // A choice made by the user is explicit, so later refreshes leave it untouched.
        automatically_selected_address_.clear();
    }

    void build_send_page(int x, int y, int width, int height) {
        send_page_ = new Fl_Group(x, y, width, height, "Send Files");
        send_page_->begin();
        const int margin = 14;
        const int label_w = 128;
        const int control_x = x + margin + label_w;
        const int button_w = 104;
        const int control_w = std::max(120, width - margin * 2 - label_w - button_w * 2 - 20);
        const int y0 = y + 8;

        make_caption(x + margin, y0, label_w, "Device name");
        send_device_name_ = new Fl_Input(control_x, y0 - 2, control_w, 28);
        send_device_name_->value("Nudglet Desktop");
        send_device_name_->maximum_size(static_cast<int>(nudglet::diagnostics::kLocalDropMaximumDeviceNameBytes));

        make_caption(x + margin, y0 + 38, label_w, "Peer QR invitation");
        invitation_input_ = new Fl_Multiline_Input(control_x, y0 + 36, control_w, 64);
        invitation_input_->maximum_size(static_cast<int>(kMaximumInvitationBytes));
        invitation_input_->tooltip("Paste the short-lived invitation payload copied by the receiving device, or scan its QR image or live camera below.");
        invitation_input_->callback(invitation_changed_callback, this);
        scan_qr_button_ = make_button(control_x + control_w + 10, y0 + 48, button_w, "Image…");
        bind(scan_qr_button_, Action::scan_qr, 5U);
        scan_camera_button_ = make_button(control_x + control_w + button_w + 18, y0 + 48, button_w, "Camera…");
        scan_camera_button_->tooltip("Scan one local QR invitation with a local camera for up to 15 seconds. Frames stay in memory and are never recorded.");
        bind(scan_camera_button_, Action::scan_camera, 13U);

        make_caption(x + margin, y0 + 108, width - margin * 2, "Selected local files (maximum 32 files, 64 MiB each, 128 MiB total)");
        files_browser_ = new Fl_Hold_Browser(x + margin, y0 + 130,
            width - margin * 2, std::max(96, height - 254));
        files_browser_->column_char('\t');
        add_files_button_ = make_button(x + margin, y0 + std::max(232, height - 116), 108, "Add files…");
        bind(add_files_button_, Action::add_files, 6U);
        remove_file_button_ = make_button(x + margin + 118, y0 + std::max(232, height - 116), 108, "Remove selected");
        bind(remove_file_button_, Action::remove_file, 7U);
        clear_files_button_ = make_button(x + margin + 236, y0 + std::max(232, height - 116), 96, "Clear list");
        bind(clear_files_button_, Action::clear_files, 8U);

        sender_consent_ = new Fl_Check_Button(x + margin, y0 + std::max(270, height - 74), width - margin * 2, 22,
            "I reviewed this exact file list and authorize sending it to the invited peer.");
        sensitive_consent_ = new Fl_Check_Button(x + margin, y0 + std::max(296, height - 48), width - margin * 2, 22,
            "I understand selected files may contain sensitive information and authorize sharing them.");
        sender_consent_->callback(consent_callback, this);
        sensitive_consent_->callback(consent_callback, this);
        send_button_ = make_button(x + width - margin - 122, y0 + std::max(288, height - 42), 122, "Send selected files", true);
        bind(send_button_, Action::send_files, 9U);
        send_button_->deactivate();
        send_page_->end();
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::start_host: start_host(); break;
        case Action::cancel: cancel_current(); break;
        case Action::copy_invite: copy_invitation(); break;
        case Action::choose_destination: choose_destination(); break;
        case Action::add_files: add_files(); break;
        case Action::remove_file: remove_selected_file(); break;
        case Action::clear_files: clear_files(); break;
        case Action::send_files: start_send(); break;
        case Action::scan_qr: scan_qr_image(); break;
        case Action::scan_camera: scan_qr_camera(); break;
        case Action::confirm_prompt: answer_prompt(true); break;
        case Action::decline_prompt: answer_prompt(false); break;
        case Action::refresh_addresses: refresh_host_addresses(); break;
        case Action::select_address: select_host_address(); break;
        }
    }

    static void consent_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->update_action_buttons();
    }

    static void invitation_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->is_busy()) return;
        self->sender_consent_->value(0);
        self->sensitive_consent_->value(0);
        self->update_action_buttons();
    }

    [[nodiscard]] std::string input_value(const Fl_Input* input) const {
        const char* value = input == nullptr ? nullptr : input->value();
        return value == nullptr ? std::string{} : std::string(value);
    }

    void set_status(std::string value) {
        status_->copy_label(clipped(std::move(value), 900U).c_str());
        status_->redraw();
    }

    void start_worker(std::string initial_status, std::function<void(std::stop_token)> task) {
        if (is_busy()) return;
        if (worker_.joinable()) worker_.join();
        state_->consent.cancel();
        {
            std::lock_guard lock(state_->mutex);
            state_->busy = true;
            state_->completion_ready = false;
            state_->status = std::move(initial_status);
            wipe_string(state_->host_invitation);
            wipe_string(state_->decoded_invitation);
            state_->invitation_expires = {};
            state_->qr.reset();
        }
        start_host_button_->deactivate();
        send_button_->deactivate();
        add_files_button_->deactivate();
        scan_qr_button_->deactivate();
        scan_camera_button_->deactivate();
        cancel_button_->activate();
        clear_prompt();
        auto state = state_;
        try {
            worker_ = std::jthread([state = std::move(state), task = std::move(task)](std::stop_token token) mutable {
                try {
                    task(token);
                } catch (const std::exception&) {
                    state->consent.cancel();
                    std::lock_guard lock(state->mutex);
                    state->status = "The local transfer stopped after an unexpected internal error. No received file is opened.";
                    state->busy = false;
                    state->completion_ready = true;
                    wipe_string(state->host_invitation);
                    wipe_string(state->decoded_invitation);
                    state->invitation_expires = {};
                    state->qr.reset();
                } catch (...) {
                    state->consent.cancel();
                    std::lock_guard lock(state->mutex);
                    state->status = "The local transfer stopped after an unexpected internal error. No received file is opened.";
                    state->busy = false;
                    state->completion_ready = true;
                    wipe_string(state->host_invitation);
                    wipe_string(state->decoded_invitation);
                    state->invitation_expires = {};
                    state->qr.reset();
                }
            });
        } catch (...) {
            {
                std::lock_guard lock(state_->mutex);
                state_->status = "A background transfer worker could not be started.";
                state_->busy = false;
                state_->completion_ready = true;
            }
            cancel_button_->deactivate();
            update_action_buttons();
        }
    }

    [[nodiscard]] bool is_busy() const {
        std::lock_guard lock(state_->mutex);
        return state_->busy;
    }

    void start_host() {
        if (is_busy()) return;
        const std::string address = input_value(host_address_);
        const std::string device_name = input_value(host_device_name_);
        const std::string directory_text = input_value(receive_directory_);
        if (address.empty() || device_name.empty() || directory_text.empty()) {
            set_status("Enter the numeric interface address and device name, then choose an existing receive folder.");
            return;
        }
        const auto directory = std::filesystem::u8path(directory_text);
        std::error_code error;
        const auto status = std::filesystem::symlink_status(directory, error);
        if (error || !std::filesystem::is_directory(status) || std::filesystem::is_symlink(status)) {
            set_status("Choose an existing local receive directory that is not a symbolic link.");
            return;
        }

        auto state = state_;
        start_worker("Binding a temporary listener to the selected local interface…",
            [state, address, device_name, directory](std::stop_token cancellation) {
                using namespace nudglet::diagnostics;
                const auto invitation_created_at = std::chrono::system_clock::now();
                const auto invite_deadline = invitation_created_at + kInvitationLifetime;
                ScopedDeadlineCancellation invite_cancel(cancellation, invite_deadline);
                const auto invite_token = invite_cancel.token();
                auto factory = nudglet::platform::make_native_local_drop_transport_factory();
                if (!factory) {
                    finish_worker(state, "The native local-network transport is unavailable on this build.");
                    return;
                }
                auto listener_result = factory->listen(address, 0U, invite_deadline, invite_token);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&listener_result)) {
                    finish_worker(state, result_message(*failure));
                    return;
                }
                auto listener = std::get<std::unique_ptr<NativeLocalDropListener>>(std::move(listener_result));
                if (!listener || listener->bound_port() == 0U) {
                    if (listener) listener->close();
                    finish_worker(state, "The selected numeric address could not be opened for a local invitation.");
                    return;
                }
                auto pairing_result = LocalDropHostPairing::create(device_name, address, listener->bound_port(),
                                                                    kInvitationLifetime, invitation_created_at);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&pairing_result)) {
                    listener->close();
                    finish_worker(state, result_message(*failure));
                    return;
                }
                auto pairing = std::get<std::unique_ptr<LocalDropHostPairing>>(std::move(pairing_result));
                std::string qr_error;
                auto qr = build_invitation_qr(pairing->qr_payload(), invite_token, qr_error);
                if (!qr) {
                    pairing->cancel();
                    listener->close();
                    finish_worker(state, qr_error.empty() ? "The pairing QR could not be built." : qr_error);
                    return;
                }
                {
                    std::lock_guard lock(state->mutex);
                    state->host_invitation.assign(pairing->qr_payload());
                    state->invitation_expires = pairing->expires_at();
                    state->qr = std::move(qr);
                    state->status = "Invitation is ready. Share the QR with the intended peer. It expires in two minutes.";
                }
                auto accepted = listener->accept(invite_token);
                listener->close();
                if (const auto* failure = std::get_if<nudglet::OperationError>(&accepted)) {
                    pairing->cancel();
                    finish_worker(state, invite_token.stop_requested() ?
                        "The pairing invitation expired or was cancelled." : result_message(*failure));
                    return;
                }
                auto transport = std::get<std::unique_ptr<NativeLocalDropRecordTransport>>(std::move(accepted));
                if (!transport) {
                    pairing->cancel();
                    finish_worker(state, "The peer connection could not be accepted.");
                    return;
                }
                auto request_record = transport->receive_record(kLocalDropMaximumPairingRecordBytes, invite_token);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&request_record)) {
                    transport->close();
                    pairing->cancel();
                    finish_worker(state, invite_token.stop_requested() ?
                        "The pairing invitation expired or was cancelled." : result_message(*failure));
                    return;
                }
                auto peer_result = pairing->receive_request(std::get<LocalDropBytes>(request_record));
                if (const auto* failure = std::get_if<nudglet::OperationError>(&peer_result)) {
                    transport->close();
                    pairing->cancel();
                    finish_worker(state, result_message(*failure));
                    return;
                }
                {
                    std::lock_guard lock(state->mutex);
                    wipe_string(state->host_invitation);
                    state->invitation_expires = {};
                    state->qr.reset();
                    state->status = "A pairing request was authenticated. Compare the safety code with the intended peer.";
                }
                const auto peer = std::get<LocalDropPeerConfirmation>(std::move(peer_result));
                const auto prompt_id = next_prompt_id(state);
                const bool user_accepted = state->consent.request(PromptKind::peer_confirmation,
                    format_confirmation_prompt(peer, true), prompt_id, pairing->expires_at(), invite_token);
                auto approval = pairing->confirm_peer(pairing->confirmation_code(), user_accepted);
                if (std::holds_alternative<nudglet::OperationError>(approval)) {
                    transport->close();
                    pairing->cancel();
                    finish_worker(state, result_message(std::get<nudglet::OperationError>(approval)));
                    return;
                }
                const auto& approval_record = std::get<LocalDropBytes>(approval);
                if (!send_record_fully(*transport, approval_record, invite_token)) {
                    transport->close();
                    pairing->cancel();
                    finish_worker(state, invite_token.stop_requested() ? "Pairing was cancelled or expired." :
                        "The authenticated pairing decision could not be delivered.");
                    return;
                }
                if (!user_accepted) {
                    transport->close();
                    pairing->cancel();
                    finish_worker(state, "The peer was declined. No file offer or file bytes were accepted.");
                    return;
                }
                auto commit_record = transport->receive_record(kLocalDropMaximumPairingRecordBytes, invite_token);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&commit_record)) {
                    transport->close();
                    pairing->cancel();
                    finish_worker(state, invite_token.stop_requested() ? "Pairing was cancelled or expired." :
                        result_message(*failure));
                    return;
                }
                auto ack_record = pairing->receive_commit(std::get<LocalDropBytes>(commit_record));
                if (const auto* failure = std::get_if<nudglet::OperationError>(&ack_record)) {
                    transport->close();
                    pairing->cancel();
                    finish_worker(state, result_message(*failure));
                    return;
                }
                const auto& ack = std::get<LocalDropBytes>(ack_record);
                if (!send_record_fully(*transport, ack, invite_token)) {
                    transport->close();
                    pairing->cancel();
                    finish_worker(state, invite_token.stop_requested() ? "Pairing was cancelled or expired." :
                        "The authenticated pairing acknowledgement could not be delivered.");
                    return;
                }
                auto session_result = pairing->acknowledgement_sent();
                if (const auto* failure = std::get_if<nudglet::OperationError>(&session_result)) {
                    transport->close();
                    finish_worker(state, result_message(*failure));
                    return;
                }
                auto session = std::get<std::unique_ptr<SecureLocalDropSession>>(std::move(session_result));
                if (!session || !session->paired_peer_verified() || !session->peer_explicitly_confirmed() ||
                    !session->encrypted_transport()) {
                    transport->close();
                    if (session) session->cancel();
                    finish_worker(state, "The session did not meet pairing and encrypted-transport requirements.");
                    return;
                }
                publish_worker_status(state, "Peer paired. Waiting for the sender's encrypted file offer; no content has been accepted.");
                ScopedDeadlineCancellation session_cancel(cancellation, session->expires_at());
                const auto token = session_cancel.token();
                const auto destination_factory = [directory](const LocalDropHandoffPayloadDescriptor& descriptor)
                    -> nudglet::OperationResult<std::unique_ptr<LocalDropStagingSink>> {
                    if (descriptor.total_bytes > kMaximumFileBytes)
                        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                                       "The offered file exceeds the desktop receive limit."};
                    auto sink_result = PrivateFileLocalDropStagingSink::create(directory, kMaximumFileBytes);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&sink_result)) return *failure;
                    std::unique_ptr<LocalDropStagingSink> sink =
                        std::get<std::unique_ptr<PrivateFileLocalDropStagingSink>>(std::move(sink_result));
                    return sink;
                };
                const auto decision = [state](const LocalDropHandoffOffer& offer, std::stop_token decision_token)
                    -> nudglet::OperationResult<bool> {
                    std::string rejection;
                    const auto prompt_text = offer_prompt(offer, rejection);
                    if (!rejection.empty()) {
                        publish_worker_status(state, rejection + " No file content was received.");
                        return false;
                    }
                    const auto id = next_prompt_id(state);
                    const bool accept = state->consent.request(PromptKind::receive_offer, prompt_text, id,
                                                               offer.expires_at, decision_token);
                    publish_worker_status(state, accept ?
                        "You accepted the exact file list. Encrypted content is being received into private staging." :
                        "The file offer was declined. No file content was received.");
                    return accept;
                };
                const auto report = receive_local_network_drop_handoff(*session, *transport, destination_factory,
                                                                        decision, token);
                std::string message;
                switch (report.status) {
                case LocalNetworkDropHandoffReceiveStatus::completed:
                    message = "Transfer complete. " + std::to_string(report.committed_payloads.size()) +
                        " file(s) were integrity verified and saved to the chosen folder. No file was opened or executed.";
                    break;
                case LocalNetworkDropHandoffReceiveStatus::declined:
                    message = "The file offer was declined or exceeded the desktop receive limits. No file content was accepted.";
                    break;
                case LocalNetworkDropHandoffReceiveStatus::cancelled:
                    message = "The transfer was cancelled. Incomplete private staging data was discarded.";
                    break;
                case LocalNetworkDropHandoffReceiveStatus::expired:
                    message = "The temporary session or file offer expired. Incomplete staging data was discarded.";
                    break;
                case LocalNetworkDropHandoffReceiveStatus::failed:
                    message = "The file transfer did not complete. Incomplete staging data was discarded.";
                    if (report.failure_code) message.append(" Details: ").append(std::string(to_string(*report.failure_code)));
                    break;
                }
                finish_worker(state, std::move(message));
            });
    }

    static void publish_worker_status(const std::shared_ptr<SharedRunState>& state, std::string message) {
        std::lock_guard lock(state->mutex);
        state->status = clipped(std::move(message), 900U);
    }

    static std::uint64_t next_prompt_id(const std::shared_ptr<SharedRunState>& state) {
        std::lock_guard lock(state->mutex);
        return ++state->prompt_sequence;
    }

    static void finish_worker(const std::shared_ptr<SharedRunState>& state, std::string message) {
        std::lock_guard lock(state->mutex);
        state->status = clipped(std::move(message), 900U);
        state->busy = false;
        state->completion_ready = true;
        wipe_string(state->host_invitation);
        wipe_string(state->decoded_invitation);
        state->invitation_expires = {};
        state->qr.reset();
    }

    void choose_destination() {
        if (is_busy()) return;
        const auto selected = choose_path(Fl_Native_File_Chooser::BROWSE_DIRECTORY, "Choose a local receive folder");
        if (!selected) return;
        receive_directory_->value(path_utf8(*selected).c_str());
    }

    void add_files() {
        if (is_busy()) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose local files to send");
        chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
        chooser.options(Fl_Native_File_Chooser::NO_OPTIONS);
        if (chooser.show() != 0) return;
        const auto original_count = files_.size();
        std::vector<std::string> rejected;
        for (int index = 0; index < chooser.count(); ++index) {
            if (files_.size() >= kMaximumSelectedFiles) {
                rejected.emplace_back("The selection reached the 32-file limit.");
                break;
            }
            const auto path = std::filesystem::u8path(chooser.filename(index));
            std::error_code error;
            const auto status = std::filesystem::symlink_status(path, error);
            if (error || !std::filesystem::is_regular_file(status) || std::filesystem::is_symlink(status)) {
                rejected.emplace_back("A selected item was skipped because it is not an ordinary local file.");
                continue;
            }
            const auto name = path_utf8(path.filename());
            if (name.empty() || std::any_of(name.begin(), name.end(), [](unsigned char byte) {
                    return byte < 0x20U || byte == 0x7fU || byte == '/' || byte == '\\';
                })) {
                rejected.emplace_back("A selected filename contains unsupported path or control characters.");
                continue;
            }
            if (std::any_of(files_.begin(), files_.end(), [&path](const SelectedFile& item) {
                    return item.path == path;
                })) continue;
            const auto size = std::filesystem::file_size(path, error);
            if (error || size > kMaximumFileBytes) {
                rejected.emplace_back("A selected file exceeds the 64 MiB limit or its size could not be read.");
                continue;
            }
            const auto selected_total = std::accumulate(files_.begin(), files_.end(), std::uint64_t{},
                [](std::uint64_t total, const SelectedFile& file) { return total + file.displayed_size; });
            if (size > kMaximumTotalBytes - std::min(selected_total, kMaximumTotalBytes)) {
                rejected.emplace_back("The selected file would exceed the 128 MiB total transfer limit.");
                continue;
            }
            files_.push_back({path, name, size});
        }
        if (files_.size() != original_count) {
            sender_consent_->value(0);
            sensitive_consent_->value(0);
        }
        refresh_file_list();
        update_action_buttons();
        if (!rejected.empty()) set_status(rejected.front());
        else set_status("Selected file names and local paths stay on this device until the encrypted offer is sent.");
    }

    void remove_selected_file() {
        if (is_busy()) return;
        const int selected = files_browser_->value();
        if (selected < 1 || static_cast<std::size_t>(selected) > files_.size()) return;
        files_.erase(files_.begin() + (selected - 1));
        sender_consent_->value(0);
        sensitive_consent_->value(0);
        refresh_file_list();
        update_action_buttons();
    }

    void clear_files() {
        if (is_busy()) return;
        files_.clear();
        sender_consent_->value(0);
        sensitive_consent_->value(0);
        refresh_file_list();
        update_action_buttons();
    }

    void refresh_file_list() {
        files_browser_->clear();
        for (const auto& file : files_) {
            std::string label = safe_display(file.safe_name);
            label.append("  [").append(std::to_string(file.displayed_size)).append(" bytes]");
            files_browser_->add(label.c_str());
        }
    }

    void start_send() {
        if (is_busy()) return;
        if (files_.empty() || files_.size() > kMaximumSelectedFiles) {
            set_status("Choose between 1 and 32 ordinary local files.");
            return;
        }
        std::string invitation = input_value(invitation_input_);
        const std::string device_name = input_value(send_device_name_);
        if (invitation.empty() || invitation.size() > kMaximumInvitationBytes || device_name.empty()) {
            set_status("Paste a valid short-lived QR invitation and enter this device's display name.");
            return;
        }
        if (!sender_consent_->value() || !sensitive_consent_->value()) {
            set_status("Review the selected names and both consent statements before sending.");
            return;
        }
        const auto selected_files = files_;
        auto state = state_;
        start_worker("Reading the selected local files through bounded no-follow handles…",
            [state, invitation = std::move(invitation), device_name, selected_files](std::stop_token cancellation) mutable {
                StringWiper invitation_wiper{invitation};
                using namespace nudglet::diagnostics;
                std::vector<CrossDeviceHandoffPayload> payloads;
                PayloadWiper wiper{payloads};
                payloads.reserve(selected_files.size());
                std::uint64_t total{};
                for (std::size_t index = 0U; index < selected_files.size(); ++index) {
                    if (cancellation.stop_requested()) {
                        finish_worker(state, "Sending was cancelled before the file offer was created.");
                        return;
                    }
                    auto read = read_selected_file(selected_files[index].path, kMaximumFileBytes, cancellation);
                    if (read.error) {
                        finish_worker(state, *read.error == OperationErrorCode::cancelled ?
                            "Sending was cancelled while reading selected files." :
                            "A selected file could not be opened as an unchanged ordinary local file within the size limit.");
                        return;
                    }
                    if (read.bytes.size() > kMaximumFileBytes ||
                        read.bytes.size() != selected_files[index].displayed_size ||
                        read.bytes.size() > kMaximumTotalBytes - total) {
                        finish_worker(state, "A selected file changed size or the transfer exceeds its per-file or 128 MiB total limit. Review the list and select again.");
                        return;
                    }
                    total += static_cast<std::uint64_t>(read.bytes.size());
                    CrossDeviceHandoffFile file;
                    file.filename = selected_files[index].safe_name;
                    file.media_type = "application/octet-stream";
                    file.privacy = CrossDeviceHandoffPrivacy::sensitive_data;
                    file.bytes = std::move(read.bytes);
                    payloads.push_back({"file-" + std::to_string(index + 1U), std::move(file)});
                    publish_worker_status(state, "Read " + std::to_string(index + 1U) + " of " +
                        std::to_string(selected_files.size()) + " selected files. Preparing their encrypted offer…");
                }
                const auto now = std::chrono::system_clock::now();
                const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
                if (now_ms < 0 || now_ms > std::numeric_limits<std::int64_t>::max() - kCrossDeviceHandoffMaximumLifetimeMs) {
                    finish_worker(state, "The temporary transfer lifetime could not be represented safely.");
                    return;
                }
                CrossDeviceHandoffManifest manifest;
                auto manifest_result = create_cross_device_handoff_manifest("localdrop-" + std::to_string(now_ms),
                    now_ms, now_ms + kCrossDeviceHandoffMaximumLifetimeMs, payloads);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&manifest_result)) {
                    finish_worker(state, result_message(*failure));
                    return;
                }
                manifest = std::get<CrossDeviceHandoffManifest>(std::move(manifest_result));
                CrossDeviceHandoffSelection selection;
                selection.sender_confirmed = true;
                selection.sensitive_content_confirmed = true;
                for (const auto& payload : payloads) selection.payload_ids.push_back(payload.id);

                DesktopJoinProvider provider(state, invitation, device_name);
                LocalNetworkDropHandoffAdapter adapter(provider);
                publish_worker_status(state, "Pairing with the invited device. Compare the six-digit safety code on both desktops before continuing.");
                const auto manifest_expiry = std::chrono::system_clock::time_point(
                    std::chrono::duration_cast<std::chrono::system_clock::duration>(
                        std::chrono::milliseconds(manifest.expires_at_unix_ms)));
                ScopedDeadlineCancellation transfer_deadline(cancellation, manifest_expiry);
                const auto report = transfer_cross_device_handoff(manifest, selection, payloads, now_ms,
                                                                   adapter, transfer_deadline.token());
                std::string message;
                switch (report.status) {
                case CrossDeviceHandoffTransferStatus::completed:
                    message = "Transfer complete. The peer reported integrity-verified receipt of " +
                        std::to_string(report.payloads.size()) + " selected file(s).";
                    break;
                case CrossDeviceHandoffTransferStatus::partial_failure:
                    message = "The transfer stopped after a partial result. Review the receiver's saved files before retrying.";
                    break;
                case CrossDeviceHandoffTransferStatus::cancelled:
                    message = "Sending was cancelled or declined. Incomplete receiver staging data was discarded.";
                    break;
                case CrossDeviceHandoffTransferStatus::expired:
                    message = "The invitation or temporary transfer session expired.";
                    break;
                case CrossDeviceHandoffTransferStatus::failed:
                    message = report.error.empty() ? "The encrypted transfer did not complete." : clipped(report.error, 600U);
                    break;
                }
                finish_worker(state, std::move(message));
            });
        invitation_input_->value("");
    }

    void scan_qr_image() {
        if (is_busy()) return;
        const auto selected = choose_path(Fl_Native_File_Chooser::BROWSE_FILE, "Choose an image containing one QR invitation");
        if (!selected) return;
        const auto path = *selected;
        auto state = state_;
        start_worker("Decoding the chosen local image and looking for exactly one QR invitation…",
            [state, path](std::stop_token cancellation) {
                using namespace nudglet::diagnostics;
                RasterImageDecodeOptions image_options;
                image_options.maximum_input_bytes = 16U << 20U;
                image_options.maximum_pixels = 4U << 20U;
                image_options.maximum_dimension = 4'096U;
                image_options.maximum_output_bytes = 16U << 20U;
                auto image_result = decode_raster_image_file(path, image_options, cancellation);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&image_result)) {
                    finish_worker(state, result_message(*failure));
                    return;
                }
                auto image = std::get<DecodedRasterImage>(std::move(image_result));
                UniversalCodeReaderOptions code_options;
                code_options.maximum_symbols = 4U;
                code_options.maximum_payload_bytes = kMaximumInvitationBytes;
                CodeImageView view{image.rgb24, image.width, image.height, image.row_stride,
                                   CodeImagePixelFormat::rgb24};
                auto codes = decode_universal_codes(view, code_options, cancellation);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&codes)) {
                    finish_worker(state, result_message(*failure));
                    return;
                }
                const auto& report = std::get<UniversalCodeReaderReport>(codes);
                if (report.results_truncated) {
                    finish_worker(state, "The image contains more code results than the scanner limit. Choose an image with one QR invitation.");
                    return;
                }
                std::vector<std::string> invitations;
                for (const auto& code : report.codes) {
                    if (code.format == "QRCode" && !code.text.empty() && code.text.size() <= kMaximumInvitationBytes)
                        invitations.push_back(code.text);
                }
                if (invitations.size() != 1U) {
                    finish_worker(state, "The selected image must contain exactly one readable QR invitation within the local size limit.");
                    return;
                }
                {
                    std::lock_guard lock(state->mutex);
                    state->status = "A QR invitation was decoded locally. Review its short expiry and start pairing when ready.";
                    state->busy = false;
                    state->completion_ready = true;
                    state->decoded_invitation = std::move(invitations.front());
                }
                state->consent.cancel();
            });
    }

    void scan_qr_camera() {
        if (is_busy()) return;
        sender_consent_->value(0);
        sensitive_consent_->value(0);
        auto state = state_;
        start_worker("Opening the local camera. Frames stay in memory while scanning for one QR invitation…",
            [state](std::stop_token cancellation) {
                auto source_result = nudglet::platform::make_native_local_camera_frame_source();
                if (const auto* failure = std::get_if<nudglet::OperationError>(&source_result)) {
                    finish_worker(state, failure->message);
                    return;
                }
                auto source = std::get<std::unique_ptr<nudglet::diagnostics::LocalDropCameraFrameSource>>(
                    std::move(source_result));
                auto scan = nudglet::diagnostics::scan_local_drop_camera_invitation(*source, cancellation);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&scan)) {
                    finish_worker(state, failure->message);
                    return;
                }
                auto invitation = std::get<std::string>(std::move(scan));
                struct InvitationWiper final {
                    std::string& value;
                    ~InvitationWiper() { wipe_string(value); }
                } invitation_wiper{invitation};
                {
                    std::lock_guard lock(state->mutex);
                    state->status = "A QR invitation was decoded locally. Review the value and explicitly authorize sending before pairing.";
                    state->decoded_invitation = std::move(invitation);
                    state->busy = false;
                    state->completion_ready = true;
                }
                state->consent.cancel();
            });
    }

    void copy_invitation() {
        std::string invitation;
        bool active{};
        {
            std::lock_guard lock(state_->mutex);
            invitation = state_->host_invitation;
            active = state_->invitation_expires > std::chrono::system_clock::now();
        }
        if (!active || invitation.empty() || invitation.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            wipe_string(invitation);
            set_status("No active invitation is available to copy.");
            return;
        }
        Fl::copy(invitation.data(), static_cast<int>(invitation.size()), 1);
        wipe_string(invitation);
        set_status("The one-use invitation text was copied. Share it only with the intended peer; it expires shortly.");
    }

    void cancel_current() {
        if (!is_busy() || !worker_.joinable()) return;
        worker_.request_stop();
        state_->consent.cancel();
        set_status("Cancellation requested. The temporary transport is closing and incomplete staging data will be discarded.");
    }

    void answer_prompt(bool accept) {
        const auto prompt = state_->consent.snapshot();
        if (prompt.kind == PromptKind::none) return;
        state_->consent.answer(prompt.id, accept);
        clear_prompt();
    }

    void clear_prompt() {
        prompt_view_->value("");
        prompt_view_->hide();
        confirm_button_->hide();
        decline_button_->hide();
    }

    void poll_state() {
        bool busy{};
        std::string status;
        std::string invitation;
        std::string decoded_invitation;
        std::shared_ptr<InvitationQr> qr;
        std::chrono::system_clock::time_point expires;
        {
            std::lock_guard lock(state_->mutex);
            busy = state_->busy;
            status = state_->status;
            invitation = state_->host_invitation;
            decoded_invitation = std::move(state_->decoded_invitation);
            state_->decoded_invitation.clear();
            qr = state_->qr;
            expires = state_->invitation_expires;
            state_->completion_ready = false;
        }
        StringWiper invitation_wiper{invitation};
        StringWiper decoded_invitation_wiper{decoded_invitation};
        if (!status.empty()) set_status(std::move(status));
        if (!decoded_invitation.empty()) {
            invitation_input_->value(decoded_invitation.c_str());
            sender_consent_->value(0);
            sensitive_consent_->value(0);
        }
        if (!invitation.empty() && expires > std::chrono::system_clock::now()) {
            copy_invite_button_->activate();
            const auto remaining = std::chrono::duration_cast<std::chrono::seconds>(expires - std::chrono::system_clock::now()).count();
            qr_status_->copy_label(("Invitation expires in " + std::to_string(std::max<std::int64_t>(0, remaining)) +
                " seconds. A peer must connect before expiry, then compare this session's safety code on both devices.").c_str());
        } else if (expires != std::chrono::system_clock::time_point{} &&
                   expires <= std::chrono::system_clock::now()) {
            {
                std::lock_guard lock(state_->mutex);
                wipe_string(state_->host_invitation);
                state_->invitation_expires = {};
                state_->qr.reset();
            }
            wipe_string(invitation);
            expires = {};
            qr.reset();
            copy_invite_button_->deactivate();
            qr_status_->copy_label("This one-use invitation has expired. Start a new host invitation to receive files.");
        } else {
            copy_invite_button_->deactivate();
        }
        if (qr && !qr_image_) {
            qr_rgb_ = qr->rgb;
            qr_image_ = std::make_unique<Fl_RGB_Image>(qr_rgb_.data(), static_cast<int>(qr->width),
                                                        static_cast<int>(qr->height), 3);
            qr_view_->image(qr_image_.get());
            qr_view_->redraw();
        } else if (!qr && qr_image_) {
            qr_view_->image(nullptr);
            qr_image_.reset();
            qr_rgb_.clear();
            qr_view_->redraw();
        }
        const auto prompt = state_->consent.snapshot();
        if (busy && prompt.kind != PromptKind::none && prompt.id != visible_prompt_id_) {
            visible_prompt_id_ = prompt.id;
            prompt_view_->value(prompt.text.c_str());
            confirm_button_->copy_label(prompt.kind == PromptKind::receive_offer ? "Accept files" : "Confirm peer");
            prompt_view_->show();
            confirm_button_->show();
            decline_button_->show();
            prompt_view_->redraw();
        } else if (prompt.kind == PromptKind::none && visible_prompt_id_ != 0U) {
            visible_prompt_id_ = 0U;
            clear_prompt();
        }
        if (!busy && worker_.joinable()) {
            worker_.join();
            cancel_button_->deactivate();
            update_action_buttons();
        }
    }

    void update_action_buttons() {
        bool busy{};
        {
            std::lock_guard lock(state_->mutex);
            busy = state_->busy;
        }
        if (busy) return;
        start_host_button_->activate();
        add_files_button_->activate();
        scan_qr_button_->activate();
        scan_camera_button_->activate();
        const bool consent = sender_consent_->value() != 0 && sensitive_consent_->value() != 0;
        if (!files_.empty() && consent) send_button_->activate(); else send_button_->deactivate();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Tabs* mode_tabs_{};
    Fl_Group* host_page_{};
    Fl_Group* send_page_{};
    Fl_Input* host_address_{};
    Fl_Choice* host_address_choice_{};
    Fl_Button* refresh_address_button_{};
    Fl_Input* host_device_name_{};
    Fl_Input* receive_directory_{};
    Fl_Button* destination_button_{};
    Fl_Button* start_host_button_{};
    Fl_Button* copy_invite_button_{};
    Fl_Box* qr_view_{};
    Fl_Box* qr_status_{};
    Fl_Input* send_device_name_{};
    Fl_Multiline_Input* invitation_input_{};
    Fl_Button* scan_qr_button_{};
    Fl_Button* scan_camera_button_{};
    Fl_Hold_Browser* files_browser_{};
    Fl_Button* add_files_button_{};
    Fl_Button* remove_file_button_{};
    Fl_Button* clear_files_button_{};
    Fl_Check_Button* sender_consent_{};
    Fl_Check_Button* sensitive_consent_{};
    Fl_Button* send_button_{};
    Fl_Button* cancel_button_{};
    Fl_Box* status_{};
    Fl_Multiline_Input* prompt_view_{};
    Fl_Button* confirm_button_{};
    Fl_Button* decline_button_{};
    std::array<ActionContext, 14U> contexts_{};
    std::vector<LocalDropHostAddress> host_address_candidates_;
    std::string automatically_selected_address_;
    std::vector<SelectedFile> files_;
    std::vector<unsigned char> qr_rgb_;
    std::unique_ptr<Fl_RGB_Image> qr_image_;
    std::shared_ptr<SharedRunState> state_;
    std::jthread worker_;
    std::uint64_t visible_prompt_id_{};
    bool poll_scheduled_{};
};

LocalNetworkDropWorkspace::LocalNetworkDropWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}
LocalNetworkDropWorkspace::~LocalNetworkDropWorkspace() = default;

} // namespace nudglet::desktop
