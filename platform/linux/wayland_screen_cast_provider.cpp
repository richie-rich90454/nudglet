// SPDX-License-Identifier: GPL-3.0-only
#include "wayland_screen_cast_provider.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(NUDGLET_HAS_WAYLAND_SCREENCAST)
#include <dbus/dbus.h>
#include <pipewire/pipewire.h>
#include <pipewire/keys.h>
#include <pipewire/thread-loop.h>
#include <spa/buffer/buffer.h>
#include <spa/param/buffers.h>
#include <spa/param/format.h>
#include <spa/param/param.h>
#include <spa/param/video/raw.h>
#include <spa/param/video/raw-utils.h>
#include <spa/pod/builder.h>
#include <spa/utils/defs.h>

#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <mutex>
#include <random>
#include <stop_token>
#include <unistd.h>
#endif

namespace nudglet::platform::linux_capture {
namespace {

constexpr std::string_view kPortalDisplayId = "wayland-portal-monitor";

OperationError unsupported(std::string message) {
    return {OperationErrorCode::unsupported, std::move(message)};
}

OperationError cancelled() {
    return {OperationErrorCode::cancelled, "Screen capture was cancelled."};
}

std::optional<OperationError> validate_portal_frame(const diagnostics::OwnedScrollCaptureFrame& frame) {
    using namespace diagnostics;
    if (frame.width == 0U || frame.height == 0U ||
        frame.width > kScrollStitcherMaximumFrameDimension ||
        frame.height > kScrollStitcherMaximumFrameDimension ||
        static_cast<std::uint64_t>(frame.width) * frame.height > kScrollStitcherMaximumFramePixels) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The selected monitor exceeds the scrolling capture frame limits."};
    }
    constexpr std::size_t bytes_per_pixel = 4U;
    if (static_cast<std::size_t>(frame.width) > std::numeric_limits<std::size_t>::max() / bytes_per_pixel) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The selected monitor dimensions exceed the memory limits."};
    }
    const auto expected_stride = static_cast<std::size_t>(frame.width) * bytes_per_pixel;
    if (frame.pixel_format != ScrollCapturePixelFormat::rgba32 || frame.row_stride != expected_stride ||
        static_cast<std::size_t>(frame.height) > std::numeric_limits<std::size_t>::max() / expected_stride ||
        frame.pixels.size() != expected_stride * static_cast<std::size_t>(frame.height)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The Wayland ScreenCast stream returned an invalid RGBA frame layout."};
    }
    return std::nullopt;
}

#if defined(NUDGLET_HAS_WAYLAND_SCREENCAST)

std::string portal_error_text(DBusError& error) {
    dbus_error_free(&error);
    return "D-Bus request failed.";
}

class MessageHandle {
public:
    explicit MessageHandle(DBusMessage* message = nullptr) : message_(message) {}
    ~MessageHandle() { if (message_ != nullptr) dbus_message_unref(message_); }
    MessageHandle(const MessageHandle&) = delete;
    MessageHandle& operator=(const MessageHandle&) = delete;
    MessageHandle(MessageHandle&& other) noexcept : message_(std::exchange(other.message_, nullptr)) {}
    MessageHandle& operator=(MessageHandle&& other) noexcept {
        if (this != &other) {
            if (message_ != nullptr) dbus_message_unref(message_);
            message_ = std::exchange(other.message_, nullptr);
        }
        return *this;
    }
    [[nodiscard]] DBusMessage* get() const { return message_; }
    [[nodiscard]] DBusMessage* release() { return std::exchange(message_, nullptr); }

private:
    DBusMessage* message_{};
};

class PendingCallHandle {
public:
    explicit PendingCallHandle(DBusPendingCall* call = nullptr) : call_(call) {}
    ~PendingCallHandle() { if (call_ != nullptr) dbus_pending_call_unref(call_); }
    PendingCallHandle(const PendingCallHandle&) = delete;
    PendingCallHandle& operator=(const PendingCallHandle&) = delete;
    [[nodiscard]] DBusPendingCall* get() const { return call_; }

private:
    DBusPendingCall* call_{};
};

class FileDescriptor {
public:
    explicit FileDescriptor(int value = -1) : value_(value) {}
    ~FileDescriptor() { if (value_ >= 0) ::close(value_); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    FileDescriptor(FileDescriptor&& other) noexcept : value_(std::exchange(other.value_, -1)) {}
    FileDescriptor& operator=(FileDescriptor&& other) noexcept {
        if (this != &other) {
            if (value_ >= 0) ::close(value_);
            value_ = std::exchange(other.value_, -1);
        }
        return *this;
    }
    [[nodiscard]] int get() const { return value_; }
    [[nodiscard]] int release() { return std::exchange(value_, -1); }

private:
    int value_{};
};

bool append_variant_string(DBusMessageIter& dictionary, const char* key, const char* value) {
    DBusMessageIter entry{};
    DBusMessageIter variant{};
    const char* key_value = key;
    const char* string_value = value;
    return dbus_message_iter_open_container(&dictionary, DBUS_TYPE_DICT_ENTRY, nullptr, &entry) &&
           dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key_value) &&
           dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, DBUS_TYPE_STRING_AS_STRING, &variant) &&
           dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &string_value) &&
           dbus_message_iter_close_container(&entry, &variant) &&
           dbus_message_iter_close_container(&dictionary, &entry);
}

bool append_variant_uint32(DBusMessageIter& dictionary, const char* key, std::uint32_t value) {
    DBusMessageIter entry{};
    DBusMessageIter variant{};
    dbus_uint32_t numeric_value = value;
    const char* key_value = key;
    return dbus_message_iter_open_container(&dictionary, DBUS_TYPE_DICT_ENTRY, nullptr, &entry) &&
           dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key_value) &&
           dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, DBUS_TYPE_UINT32_AS_STRING, &variant) &&
           dbus_message_iter_append_basic(&variant, DBUS_TYPE_UINT32, &numeric_value) &&
           dbus_message_iter_close_container(&entry, &variant) &&
           dbus_message_iter_close_container(&dictionary, &entry);
}

bool append_variant_boolean(DBusMessageIter& dictionary, const char* key, bool value) {
    DBusMessageIter entry{};
    DBusMessageIter variant{};
    dbus_bool_t bool_value = value ? TRUE : FALSE;
    const char* key_value = key;
    return dbus_message_iter_open_container(&dictionary, DBUS_TYPE_DICT_ENTRY, nullptr, &entry) &&
           dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key_value) &&
           dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, DBUS_TYPE_BOOLEAN_AS_STRING, &variant) &&
           dbus_message_iter_append_basic(&variant, DBUS_TYPE_BOOLEAN, &bool_value) &&
           dbus_message_iter_close_container(&entry, &variant) &&
           dbus_message_iter_close_container(&dictionary, &entry);
}

bool append_empty_options(DBusMessageIter& message) {
    DBusMessageIter options{};
    return dbus_message_iter_open_container(&message, DBUS_TYPE_ARRAY, "{sv}", &options) &&
           dbus_message_iter_close_container(&message, &options);
}

bool append_token_options(DBusMessageIter& message, const std::string& token) {
    DBusMessageIter options{};
    if (!dbus_message_iter_open_container(&message, DBUS_TYPE_ARRAY, "{sv}", &options)) return false;
    const bool appended = append_variant_string(options, "handle_token", token.c_str());
    const bool closed = dbus_message_iter_close_container(&message, &options);
    return appended && closed;
}

bool append_selection_options(DBusMessageIter& message, const std::string& token) {
    DBusMessageIter options{};
    if (!dbus_message_iter_open_container(&message, DBUS_TYPE_ARRAY, "{sv}", &options)) return false;
    const bool appended = append_variant_string(options, "handle_token", token.c_str()) &&
                          append_variant_uint32(options, "types", 1U) &&
                          append_variant_boolean(options, "multiple", false);
    const bool closed = dbus_message_iter_close_container(&message, &options);
    return appended && closed;
}

std::string make_token() {
    static std::atomic<std::uint64_t> sequence{0U};
    std::random_device source;
    const auto random_value = (static_cast<std::uint64_t>(source()) << 32U) ^ source();
    const auto serial = sequence.fetch_add(1U, std::memory_order_relaxed);
    constexpr char digits[] = "0123456789abcdef";
    std::string token = "nudglet_";
    token.reserve(8U + 16U + 16U);
    for (int shift = 60; shift >= 0; shift -= 4) token.push_back(digits[(random_value >> shift) & 0x0fU]);
    token.push_back('_');
    for (int shift = 60; shift >= 0; shift -= 4) token.push_back(digits[(serial >> shift) & 0x0fU]);
    return token;
}

class PipeWireScreenCaptureStream;

class PortalPipeWireSession final : public WaylandScreenCastSession {
public:
    PortalPipeWireSession() = default;
    ~PortalPipeWireSession() override { close(); }

    [[nodiscard]] OperationResult<std::monostate> start(std::stop_token cancellation);
    [[nodiscard]] OperationResult<diagnostics::OwnedScrollCaptureFrame>
    capture_frame(std::stop_token cancellation) override;
    void close() noexcept override;

private:
    struct PortalStream {
        std::uint32_t node_id{};
        std::optional<std::uint64_t> serial;
    };

    [[nodiscard]] OperationResult<std::monostate> connect_to_session_bus();
    [[nodiscard]] OperationResult<DBusMessage*> call_method(DBusMessage* request,
                                                            std::stop_token cancellation,
                                                            std::string_view request_path = {});
    [[nodiscard]] OperationResult<DBusMessage*> wait_for_portal_response(DBusMessage* request,
                                                                         std::string_view request_path,
                                                                         std::stop_token cancellation);
    [[nodiscard]] OperationResult<DBusMessage*> request_portal(const char* method,
                                                               const std::string* session_path,
                                                               std::stop_token cancellation,
                                                               const std::string* parent_window = nullptr,
                                                               bool select_sources = false);
    [[nodiscard]] OperationResult<std::string> invoke_portal_request(const char* method,
                                                                     const std::string* session_path,
                                                                     std::stop_token cancellation,
                                                                     const std::string* parent_window = nullptr,
                                                                     bool select_sources = false);
    [[nodiscard]] OperationResult<std::pair<std::string, PortalStream>> parse_start_response(
        DBusMessage* response);
    [[nodiscard]] OperationResult<FileDescriptor> open_pipewire_remote(std::stop_token cancellation);
    void close_request(std::string_view request_path) noexcept;
    void close_portal_session() noexcept;
    static DBusHandlerResult filter_message(DBusConnection* connection, DBusMessage* message, void* user_data);

    DBusConnection* connection_{};
    std::mutex response_mutex_;
    std::vector<MessageHandle> responses_;
    std::string session_path_;
    std::unique_ptr<PipeWireScreenCaptureStream> pipewire_;
    bool match_installed_{};
    bool filter_installed_{};
    bool started_{};
    bool closed_{};
};

class PipeWireScreenCaptureStream {
public:
    PipeWireScreenCaptureStream() = default;
    ~PipeWireScreenCaptureStream() { close(); }
    PipeWireScreenCaptureStream(const PipeWireScreenCaptureStream&) = delete;
    PipeWireScreenCaptureStream& operator=(const PipeWireScreenCaptureStream&) = delete;

    [[nodiscard]] OperationResult<std::monostate> start(FileDescriptor remote_fd,
                                                        std::uint32_t node_id,
                                                        std::optional<std::uint64_t> serial,
                                                        std::stop_token cancellation);
    [[nodiscard]] OperationResult<diagnostics::OwnedScrollCaptureFrame>
    next_frame(std::stop_token cancellation);
    void close() noexcept;

private:
    static void on_state_changed(void* data, pw_stream_state old_state, pw_stream_state state,
                                 const char* error);
    static void on_param_changed(void* data, std::uint32_t id, const spa_pod* parameter);
    static void on_process(void* data);
    void fail_locked(std::string message);

    pw_thread_loop* loop_{};
    pw_context* context_{};
    pw_core* core_{};
    pw_stream* stream_{};
    spa_hook stream_listener_{};
    spa_video_info_raw video_info_{};
    std::optional<diagnostics::OwnedScrollCaptureFrame> frame_;
    std::optional<OperationError> error_;
    std::stop_token cancellation_;
    bool started_{};
    bool loop_running_{};
    bool closed_{};
};

#endif // NUDGLET_HAS_WAYLAND_SCREENCAST

} // namespace

WaylandScreenCastNativeBackend::WaylandScreenCastNativeBackend(WaylandScreenCastSessionFactory session_factory)
    : session_factory_(std::move(session_factory)) {}

WaylandScreenCastNativeBackend::~WaylandScreenCastNativeBackend() {
    if (session_) session_->close();
}

OperationResult<std::vector<ScrollCaptureDisplay>> WaylandScreenCastNativeBackend::list_displays() {
    if (!session_factory_) {
        return unsupported("Wayland screen capture requires the optional libdbus-1 and PipeWire build dependencies. The system ScreenCast portal is not available in this build.");
    }
    return std::vector<ScrollCaptureDisplay>{{std::string(kPortalDisplayId),
                                               "Monitor selected in the system share dialog", 0, 0, 0U, 0U, true}};
}

OperationResult<diagnostics::OwnedScrollCaptureFrame>
WaylandScreenCastNativeBackend::capture_display(std::string_view display_id, std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    if (captured_frames_ >= diagnostics::kScrollStitcherMaximumFrames) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The Wayland capture session reached its 32-frame limit."};
    }
    if (display_id != kPortalDisplayId) {
        return OperationError{OperationErrorCode::not_found,
                              "The requested Wayland monitor selection is no longer available."};
    }
    if (!session_) {
        if (!session_factory_) {
            return unsupported("Wayland screen capture requires the optional libdbus-1 and PipeWire build dependencies. The system ScreenCast portal is not available in this build.");
        }
        auto created = session_factory_(cancellation);
        if (auto* error = std::get_if<OperationError>(&created)) return *error;
        session_ = std::get<std::unique_ptr<WaylandScreenCastSession>>(std::move(created));
        if (!session_) {
            return OperationError{OperationErrorCode::internal_error,
                                  "The Wayland ScreenCast session could not be created."};
        }
    }
    auto frame_result = session_->capture_frame(cancellation);
    if (auto* error = std::get_if<OperationError>(&frame_result)) {
        session_->close();
        session_.reset();
        return *error;
    }
    if (cancellation.stop_requested()) {
        session_->close();
        session_.reset();
        return cancelled();
    }
    auto frame = std::get<diagnostics::OwnedScrollCaptureFrame>(std::move(frame_result));
    if (const auto layout_error = validate_portal_frame(frame)) {
        session_->close();
        session_.reset();
        return *layout_error;
    }
    if (frame.pixels.size() > diagnostics::kScrollStitcherMaximumInputBytes - captured_bytes_) {
        session_->close();
        session_.reset();
        return OperationError{OperationErrorCode::invalid_input,
                              "The Wayland capture session reached its bounded in-memory frame limit."};
    }
    captured_bytes_ += frame.pixels.size();
    ++captured_frames_;
    return frame;
}

std::unique_ptr<NativeScrollCaptureBackend> make_wayland_screen_cast_backend() {
#if defined(NUDGLET_HAS_WAYLAND_SCREENCAST)
    return std::make_unique<WaylandScreenCastNativeBackend>([] (std::stop_token cancellation)
        -> OperationResult<std::unique_ptr<WaylandScreenCastSession>> {
        if (cancellation.stop_requested()) return cancelled();
        auto session = std::make_unique<PortalPipeWireSession>();
        auto started = session->start(cancellation);
        if (auto* error = std::get_if<OperationError>(&started)) return *error;
        return std::unique_ptr<WaylandScreenCastSession>(std::move(session));
    });
#else
    return std::make_unique<WaylandScreenCastNativeBackend>(WaylandScreenCastSessionFactory{});
#endif
}

#if defined(NUDGLET_HAS_WAYLAND_SCREENCAST)
namespace {

OperationResult<std::monostate> PortalPipeWireSession::connect_to_session_bus() {
    static std::once_flag dbus_thread_setup;
    static bool dbus_thread_setup_succeeded{};
    std::call_once(dbus_thread_setup, [] { dbus_thread_setup_succeeded = dbus_threads_init_default() != FALSE; });
    if (!dbus_thread_setup_succeeded) {
        return OperationError{OperationErrorCode::unsupported,
                              "The session bus cannot safely support the Wayland ScreenCast permission flow."};
    }
    DBusError error;
    dbus_error_init(&error);
    connection_ = dbus_bus_get_private(DBUS_BUS_SESSION, &error);
    if (connection_ == nullptr) {
        if (dbus_error_is_set(&error)) dbus_error_free(&error);
        return OperationError{OperationErrorCode::unsupported,
                              "The Wayland desktop session bus is unavailable for the ScreenCast permission flow."};
    }
    dbus_connection_set_exit_on_disconnect(connection_, FALSE);
    const char* match = "type='signal',sender='org.freedesktop.portal.Desktop',interface='org.freedesktop.portal.Request',member='Response'";
    dbus_bus_add_match(connection_, match, &error);
    if (dbus_error_is_set(&error)) {
        const auto detail = portal_error_text(error);
        return OperationError{OperationErrorCode::unsupported,
                              "The desktop ScreenCast permission flow could not subscribe for its response: " + detail};
    }
    match_installed_ = true;
    if (!dbus_connection_add_filter(connection_, &PortalPipeWireSession::filter_message, this, nullptr)) {
        return OperationError{OperationErrorCode::internal_error,
                              "The desktop ScreenCast permission response handler could not be installed."};
    }
    filter_installed_ = true;
    return std::monostate{};
}

DBusHandlerResult PortalPipeWireSession::filter_message(DBusConnection*, DBusMessage* message, void* user_data) {
    auto* self = static_cast<PortalPipeWireSession*>(user_data);
    if (dbus_message_get_type(message) != DBUS_MESSAGE_TYPE_SIGNAL ||
        !dbus_message_is_signal(message, "org.freedesktop.portal.Request", "Response")) {
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }
    std::lock_guard lock(self->response_mutex_);
    if (self->responses_.size() >= 16U) {
        self->responses_.erase(self->responses_.begin());
    }
    self->responses_.emplace_back(dbus_message_ref(message));
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

OperationResult<DBusMessage*> PortalPipeWireSession::call_method(DBusMessage* request,
                                                                 std::stop_token cancellation,
                                                                 std::string_view request_path) {
    if (connection_ == nullptr || request == nullptr) {
        if (request != nullptr) dbus_message_unref(request);
        return OperationError{OperationErrorCode::internal_error,
                              "The desktop ScreenCast request could not be prepared."};
    }
    DBusPendingCall* raw_pending{};
    if (!dbus_connection_send_with_reply(connection_, request, &raw_pending, 10000)) {
        dbus_message_unref(request);
        return OperationError{OperationErrorCode::io_error,
                              "The desktop ScreenCast request could not be sent."};
    }
    dbus_message_unref(request);
    PendingCallHandle pending(raw_pending);
    dbus_connection_flush(connection_);
    while (!dbus_pending_call_get_completed(pending.get())) {
        if (cancellation.stop_requested()) {
            dbus_pending_call_cancel(pending.get());
            if (!request_path.empty()) close_request(request_path);
            return cancelled();
        }
        if (!dbus_connection_read_write_dispatch(connection_, 100)) {
            return OperationError{OperationErrorCode::io_error,
                                  "The desktop session bus disconnected during screen capture."};
        }
    }
    MessageHandle reply(dbus_pending_call_steal_reply(pending.get()));
    if (!reply.get()) {
        return OperationError{OperationErrorCode::io_error,
                              "The desktop ScreenCast request returned no response."};
    }
    if (dbus_message_get_type(reply.get()) == DBUS_MESSAGE_TYPE_ERROR) {
        const char* name = dbus_message_get_error_name(reply.get());
        if (name != nullptr && (std::string_view(name) == DBUS_ERROR_SERVICE_UNKNOWN ||
                                std::string_view(name) == DBUS_ERROR_NAME_HAS_NO_OWNER)) {
            return unsupported("The XDG Desktop Portal ScreenCast service is unavailable in this Wayland session.");
        }
        if (name != nullptr && std::string_view(name) == "org.freedesktop.portal.Error.NotAllowed") {
            return OperationError{OperationErrorCode::permission_denied,
                                  "The desktop did not authorize the ScreenCast stream."};
        }
        return OperationError{OperationErrorCode::io_error,
                              "The desktop ScreenCast request was rejected by the session bus."};
    }
    return reply.release();
}

OperationResult<DBusMessage*> PortalPipeWireSession::wait_for_portal_response(DBusMessage* request,
                                                                              std::string_view request_path,
                                                                              std::stop_token cancellation) {
    auto method_reply = call_method(request, cancellation, request_path);
    if (auto* error = std::get_if<OperationError>(&method_reply)) return *error;
    MessageHandle reply(std::get<DBusMessage*>(method_reply));
    const char* returned_path{};
    DBusError error;
    dbus_error_init(&error);
    if (!dbus_message_get_args(reply.get(), &error, DBUS_TYPE_OBJECT_PATH, &returned_path, DBUS_TYPE_INVALID)) {
        const auto detail = portal_error_text(error);
        return OperationError{OperationErrorCode::io_error,
                              "The desktop ScreenCast request did not return its response handle: " + detail};
    }
    const std::string actual_path(returned_path);
    while (true) {
        if (cancellation.stop_requested()) {
            close_request(actual_path);
            return cancelled();
        }
        {
            std::lock_guard lock(response_mutex_);
            const auto response = std::find_if(responses_.begin(), responses_.end(), [&](const auto& signal) {
                const char* signal_path = dbus_message_get_path(signal.get());
                return signal_path != nullptr && actual_path == signal_path;
            });
            if (response != responses_.end()) {
                MessageHandle captured(std::move(*response));
                responses_.erase(response);
                DBusMessageIter arguments{};
                dbus_message_iter_init(captured.get(), &arguments);
                dbus_uint32_t status{};
                if (dbus_message_iter_get_arg_type(&arguments) != DBUS_TYPE_UINT32) {
                    return OperationError{OperationErrorCode::io_error,
                                          "The desktop ScreenCast permission response was malformed."};
                }
                dbus_message_iter_get_basic(&arguments, &status);
                if (status == 1U) return cancelled();
                if (status != 0U) {
                    return OperationError{OperationErrorCode::permission_denied,
                                          "The desktop could not authorize the ScreenCast stream."};
                }
                DBusMessageIter results{};
                if (!dbus_message_iter_next(&arguments) ||
                    dbus_message_iter_get_arg_type(&arguments) != DBUS_TYPE_ARRAY) {
                    return OperationError{OperationErrorCode::io_error,
                                          "The desktop ScreenCast permission response contained no result data."};
                }
                dbus_message_iter_recurse(&arguments, &results);
                // Preserve the signal message as a standalone response for the portal method parser.
                return captured.release();
            }
        }
        if (!dbus_connection_read_write_dispatch(connection_, 100)) {
            return OperationError{OperationErrorCode::io_error,
                                  "The desktop session bus disconnected while waiting for permission."};
        }
    }
}

OperationResult<DBusMessage*> PortalPipeWireSession::request_portal(const char* method,
                                                                    const std::string* session_path,
                                                                    std::stop_token cancellation,
                                                                    const std::string* parent_window,
                                                                    bool select_sources) {
    const auto token = make_token();
    const char* unique_name = dbus_bus_get_unique_name(connection_);
    if (unique_name == nullptr || unique_name[0] != ':') {
        return OperationError{OperationErrorCode::io_error,
                              "The desktop ScreenCast session has no unique bus identity."};
    }
    std::string sender(unique_name + 1);
    std::replace(sender.begin(), sender.end(), '.', '_');
    const auto expected_path = "/org/freedesktop/portal/desktop/request/" + sender + "/" + token;

    MessageHandle request(dbus_message_new_method_call("org.freedesktop.portal.Desktop",
                                                       "/org/freedesktop/portal/desktop",
                                                       "org.freedesktop.portal.ScreenCast", method));
    if (!request.get()) {
        return OperationError{OperationErrorCode::internal_error,
                              "The desktop ScreenCast method call could not be allocated."};
    }
    DBusMessageIter arguments{};
    dbus_message_iter_init_append(request.get(), &arguments);
    if (session_path != nullptr) {
        const char* path = session_path->c_str();
        if (!dbus_message_iter_append_basic(&arguments, DBUS_TYPE_OBJECT_PATH, &path)) {
            return OperationError{OperationErrorCode::internal_error,
                                  "The desktop ScreenCast session handle could not be encoded."};
        }
    }
    if (parent_window != nullptr) {
        const char* parent = parent_window->c_str();
        if (!dbus_message_iter_append_basic(&arguments, DBUS_TYPE_STRING, &parent)) {
            return OperationError{OperationErrorCode::internal_error,
                                  "The desktop ScreenCast parent window could not be encoded."};
        }
    }
    const bool appended = select_sources ? append_selection_options(arguments, token)
                                         : append_token_options(arguments, token);
    if (!appended) {
        return OperationError{OperationErrorCode::internal_error,
                              "The desktop ScreenCast options could not be encoded."};
    }
    return wait_for_portal_response(request.release(), expected_path, cancellation);
}

OperationResult<std::string> PortalPipeWireSession::invoke_portal_request(const char* method,
                                                                           const std::string* session_path,
                                                                           std::stop_token cancellation,
                                                                           const std::string* parent_window,
                                                                           bool select_sources) {
    auto response_result = request_portal(method, session_path, cancellation, parent_window, select_sources);
    if (auto* error = std::get_if<OperationError>(&response_result)) return *error;
    MessageHandle response(std::get<DBusMessage*>(response_result));
    DBusMessageIter args{};
    dbus_message_iter_init(response.get(), &args);
    if (dbus_message_iter_get_arg_type(&args) != DBUS_TYPE_UINT32) {
        return OperationError{OperationErrorCode::io_error,
                              "The desktop ScreenCast response has an invalid status."};
    }
    dbus_uint32_t status{};
    dbus_message_iter_get_basic(&args, &status);
    if (status != 0U) return cancelled();
    dbus_message_iter_next(&args);
    DBusMessageIter results{};
    if (dbus_message_iter_get_arg_type(&args) != DBUS_TYPE_ARRAY) {
        return OperationError{OperationErrorCode::io_error,
                              "The desktop ScreenCast response has invalid result data."};
    }
    dbus_message_iter_recurse(&args, &results);
    while (dbus_message_iter_get_arg_type(&results) != DBUS_TYPE_INVALID) {
        DBusMessageIter entry{};
        dbus_message_iter_recurse(&results, &entry);
        const char* key{};
        if (dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_STRING) {
            dbus_message_iter_next(&results);
            continue;
        }
        dbus_message_iter_get_basic(&entry, &key);
        if (std::string_view(key) == "session_handle") {
            dbus_message_iter_next(&entry);
            DBusMessageIter variant{};
            dbus_message_iter_recurse(&entry, &variant);
            const auto type = dbus_message_iter_get_arg_type(&variant);
            if (type == DBUS_TYPE_STRING || type == DBUS_TYPE_OBJECT_PATH) {
                const char* path{};
                dbus_message_iter_get_basic(&variant, &path);
                return std::string(path);
            }
            return OperationError{OperationErrorCode::io_error,
                                  "The desktop ScreenCast session handle has an invalid type."};
        }
        dbus_message_iter_next(&results);
    }
    // SelectSources and Start have no session_handle in their results. The caller already knows
    // the session path and only needs the response to complete successfully.
    if (session_path != nullptr) return *session_path;
    return OperationError{OperationErrorCode::io_error,
                          "The desktop ScreenCast session creation returned no session handle."};
}

OperationResult<std::pair<std::string, PortalPipeWireSession::PortalStream>>
PortalPipeWireSession::parse_start_response(DBusMessage* response) {
    DBusMessageIter arguments{};
    if (!dbus_message_iter_init(response, &arguments) ||
        dbus_message_iter_get_arg_type(&arguments) != DBUS_TYPE_UINT32 || !dbus_message_iter_next(&arguments) ||
        dbus_message_iter_get_arg_type(&arguments) != DBUS_TYPE_ARRAY) {
        return OperationError{OperationErrorCode::io_error,
                              "The desktop ScreenCast permission response did not include stream metadata."};
    }
    DBusMessageIter results{};
    dbus_message_iter_recurse(&arguments, &results);
    std::optional<PortalStream> portal_stream;
    while (dbus_message_iter_get_arg_type(&results) != DBUS_TYPE_INVALID) {
        DBusMessageIter entry{};
        dbus_message_iter_recurse(&results, &entry);
        const char* key{};
        if (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
            dbus_message_iter_get_basic(&entry, &key);
            if (std::string_view(key) == "streams") {
                dbus_message_iter_next(&entry);
                DBusMessageIter variant{};
                dbus_message_iter_recurse(&entry, &variant);
                if (dbus_message_iter_get_arg_type(&variant) != DBUS_TYPE_ARRAY) {
                    return OperationError{OperationErrorCode::io_error,
                                          "The ScreenCast portal returned a malformed stream list."};
                }
                DBusMessageIter streams{};
                dbus_message_iter_recurse(&variant, &streams);
                if (dbus_message_iter_get_arg_type(&streams) == DBUS_TYPE_INVALID) {
                    return OperationError{OperationErrorCode::unsupported,
                                          "The ScreenCast permission was granted without a monitor stream."};
                }
                if (dbus_message_iter_get_arg_type(&streams) != DBUS_TYPE_STRUCT) {
                    return OperationError{OperationErrorCode::io_error,
                                          "The ScreenCast portal returned an invalid stream entry."};
                }
                DBusMessageIter stream_entry{};
                dbus_message_iter_recurse(&streams, &stream_entry);
                if (dbus_message_iter_get_arg_type(&stream_entry) != DBUS_TYPE_UINT32) {
                    return OperationError{OperationErrorCode::io_error,
                                          "The ScreenCast stream omitted its PipeWire node identifier."};
                }
                PortalStream parsed{};
                dbus_message_iter_get_basic(&stream_entry, &parsed.node_id);
                if (!dbus_message_iter_next(&stream_entry) ||
                    dbus_message_iter_get_arg_type(&stream_entry) != DBUS_TYPE_ARRAY) {
                    return OperationError{OperationErrorCode::io_error,
                                          "The ScreenCast stream metadata was malformed."};
                }
                DBusMessageIter properties{};
                dbus_message_iter_recurse(&stream_entry, &properties);
                std::optional<std::uint32_t> source_type;
                while (dbus_message_iter_get_arg_type(&properties) != DBUS_TYPE_INVALID) {
                    DBusMessageIter property{};
                    dbus_message_iter_recurse(&properties, &property);
                    const char* property_name{};
                    if (dbus_message_iter_get_arg_type(&property) == DBUS_TYPE_STRING) {
                        dbus_message_iter_get_basic(&property, &property_name);
                        if (std::string_view(property_name) == "source_type") {
                            dbus_message_iter_next(&property);
                            DBusMessageIter value{};
                            dbus_message_iter_recurse(&property, &value);
                            if (dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_UINT32) {
                                dbus_uint32_t source{};
                                dbus_message_iter_get_basic(&value, &source);
                                source_type = source;
                            }
                        } else if (std::string_view(property_name) == "pipewire-serial") {
                            dbus_message_iter_next(&property);
                            DBusMessageIter value{};
                            dbus_message_iter_recurse(&property, &value);
                            if (dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_UINT64) {
                                dbus_uint64_t serial{};
                                dbus_message_iter_get_basic(&value, &serial);
                                parsed.serial = serial;
                            }
                        }
                    }
                    dbus_message_iter_next(&properties);
                }
                if (source_type && *source_type != 1U) {
                    return OperationError{OperationErrorCode::unsupported,
                                          "The portal selected a non-monitor source; this workflow captures monitors only."};
                }
                portal_stream = parsed;
                dbus_message_iter_next(&streams);
                if (dbus_message_iter_get_arg_type(&streams) != DBUS_TYPE_INVALID) {
                    return OperationError{OperationErrorCode::unsupported,
                                          "The desktop selected more than one monitor; this capture session accepts one display."};
                }
                break;
            }
        }
        dbus_message_iter_next(&results);
    }
    if (!portal_stream) {
        return OperationError{OperationErrorCode::unsupported,
                              "The desktop ScreenCast permission response contained no selected monitor."};
    }
    return std::pair{session_path_, *portal_stream};
}

OperationResult<FileDescriptor> PortalPipeWireSession::open_pipewire_remote(std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    MessageHandle request(dbus_message_new_method_call("org.freedesktop.portal.Desktop",
                                                       "/org/freedesktop/portal/desktop",
                                                       "org.freedesktop.portal.ScreenCast",
                                                       "OpenPipeWireRemote"));
    if (!request.get()) {
        return OperationError{OperationErrorCode::internal_error,
                              "The desktop PipeWire stream request could not be allocated."};
    }
    DBusMessageIter arguments{};
    dbus_message_iter_init_append(request.get(), &arguments);
    const char* session = session_path_.c_str();
    if (!dbus_message_iter_append_basic(&arguments, DBUS_TYPE_OBJECT_PATH, &session) ||
        !append_empty_options(arguments)) {
        return OperationError{OperationErrorCode::internal_error,
                              "The desktop PipeWire stream request could not be encoded."};
    }
    auto result = call_method(request.release(), cancellation);
    if (auto* error = std::get_if<OperationError>(&result)) return *error;
    MessageHandle reply(std::get<DBusMessage*>(result));
    DBusMessageIter response{};
    if (!dbus_message_iter_init(reply.get(), &response) ||
        dbus_message_iter_get_arg_type(&response) != DBUS_TYPE_UNIX_FD) {
        return OperationError{OperationErrorCode::io_error,
                              "The desktop portal returned no PipeWire stream file descriptor."};
    }
    int received_fd{-1};
    dbus_message_iter_get_basic(&response, &received_fd);
    const int owned_fd = ::fcntl(received_fd, F_DUPFD_CLOEXEC, 0);
    if (owned_fd < 0) {
        return OperationError{OperationErrorCode::io_error,
                              "The PipeWire stream file descriptor could not be retained safely."};
    }
    return FileDescriptor(owned_fd);
}

void PipeWireScreenCaptureStream::fail_locked(std::string message) {
    if (!error_) error_ = OperationError{OperationErrorCode::io_error, std::move(message)};
    if (loop_ != nullptr) pw_thread_loop_signal(loop_, false);
}

void PipeWireScreenCaptureStream::on_state_changed(void* data, pw_stream_state, pw_stream_state state,
                                                    const char*) {
    auto* self = static_cast<PipeWireScreenCaptureStream*>(data);
    if (state == PW_STREAM_STATE_ERROR) {
        self->fail_locked("The PipeWire screen stream stopped unexpectedly.");
    } else if (state == PW_STREAM_STATE_STREAMING && self->loop_ != nullptr) {
        pw_thread_loop_signal(self->loop_, false);
    }
}

void PipeWireScreenCaptureStream::on_param_changed(void* data, std::uint32_t id, const spa_pod* parameter) {
    auto* self = static_cast<PipeWireScreenCaptureStream*>(data);
    if (id != SPA_PARAM_Format || parameter == nullptr) return;
    spa_video_info_raw parsed{};
    if (spa_format_video_raw_parse(parameter, &parsed) < 0 || parsed.format != SPA_VIDEO_FORMAT_BGRA) {
        self->fail_locked("The PipeWire screen stream did not negotiate the required bounded BGRA format.");
        return;
    }
    if (parsed.size.width == 0U || parsed.size.height == 0U ||
        parsed.size.width > diagnostics::kScrollStitcherMaximumFrameDimension ||
        parsed.size.height > diagnostics::kScrollStitcherMaximumFrameDimension ||
        static_cast<std::uint64_t>(parsed.size.width) * parsed.size.height >
            diagnostics::kScrollStitcherMaximumFramePixels) {
        self->fail_locked("The PipeWire monitor dimensions exceed the scrolling capture limits.");
        return;
    }
    // Ask the remote for CPU-mappable memory. The portal file descriptor intentionally limits the
    // PipeWire graph to the consented session; no DMA-BUF is imported outside that stream.
    std::array<std::uint8_t, 512U> parameter_storage{};
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(parameter_storage.data(), parameter_storage.size());
    const auto packed_stride = static_cast<std::int32_t>(parsed.size.width * 4U);
    const auto packed_size = static_cast<std::int32_t>(parsed.size.width * parsed.size.height * 4U);
    const auto mapped_types = static_cast<std::int32_t>((1U << SPA_DATA_MemPtr) | (1U << SPA_DATA_MemFd));
    const spa_pod* buffer_parameters[1]{};
    buffer_parameters[0] = spa_pod_builder_add_object(
        &builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
        SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_size, SPA_POD_Int(packed_size),
        SPA_PARAM_BUFFERS_stride, SPA_POD_Int(packed_stride),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(mapped_types));
    if (buffer_parameters[0] == nullptr ||
        pw_stream_update_params(self->stream_, buffer_parameters, 1U) < 0) {
        self->fail_locked("The PipeWire screen stream could not request a bounded CPU-mappable frame buffer.");
        return;
    }
    self->video_info_ = parsed;
    if (self->loop_ != nullptr) pw_thread_loop_signal(self->loop_, false);
}

void PipeWireScreenCaptureStream::on_process(void* data) {
    auto* self = static_cast<PipeWireScreenCaptureStream*>(data);
    if (self->stream_ == nullptr) return;
    pw_buffer* wrapper = pw_stream_dequeue_buffer(self->stream_);
    if (wrapper == nullptr) return;
    if (self->cancellation_.stop_requested()) {
        self->error_ = cancelled();
        pw_thread_loop_signal(self->loop_, false);
        (void)pw_stream_queue_buffer(self->stream_, wrapper);
        return;
    }
    spa_buffer* buffer = wrapper->buffer;
    if (buffer == nullptr || buffer->n_datas == 0U || buffer->datas == nullptr) {
        self->fail_locked("The PipeWire screen stream returned an empty frame buffer.");
        (void)pw_stream_queue_buffer(self->stream_, wrapper);
        return;
    }
    if (!self->frame_ && !self->error_) {
        auto& video = self->video_info_;
        const auto width = video.size.width;
        const auto height = video.size.height;
        if (video.format != SPA_VIDEO_FORMAT_BGRA || width == 0U || height == 0U ||
            width > diagnostics::kScrollStitcherMaximumFrameDimension ||
            height > diagnostics::kScrollStitcherMaximumFrameDimension ||
            static_cast<std::uint64_t>(width) * height > diagnostics::kScrollStitcherMaximumFramePixels) {
            self->fail_locked("The PipeWire monitor dimensions exceed the scrolling capture limits.");
        } else {
            const auto& data_plane = buffer->datas[0];
            const auto* chunk = data_plane.chunk;
            const auto minimum_stride = static_cast<std::uint64_t>(width) * 4U;
            if (data_plane.data == nullptr || chunk == nullptr || chunk->stride <= 0 ||
                static_cast<std::uint64_t>(chunk->stride) < minimum_stride ||
                chunk->offset > data_plane.maxsize || chunk->size > data_plane.maxsize - chunk->offset) {
                self->fail_locked("The PipeWire monitor buffer has an invalid memory layout.");
            } else {
                const auto source_stride = static_cast<std::uint64_t>(chunk->stride);
                const auto required_source_size = source_stride * (height - 1U) + minimum_stride;
                if (required_source_size > chunk->size ||
                    static_cast<std::uint64_t>(width) >
                        std::numeric_limits<std::size_t>::max() / 4U / height) {
                    self->fail_locked("The PipeWire monitor frame exceeded its bounded buffer size.");
                } else {
                    try {
                        diagnostics::OwnedScrollCaptureFrame frame;
                        frame.width = width;
                        frame.height = height;
                        frame.row_stride = static_cast<std::size_t>(width) * 4U;
                        frame.pixel_format = diagnostics::ScrollCapturePixelFormat::rgba32;
                        frame.pixels.resize(frame.row_stride * height);
                        const auto* source = static_cast<const std::uint8_t*>(data_plane.data) + chunk->offset;
                        for (std::uint32_t row = 0U; row < height; ++row) {
                            if (self->cancellation_.stop_requested()) {
                                self->error_ = cancelled();
                                pw_thread_loop_signal(self->loop_, false);
                                break;
                            }
                            const auto* source_row = source + static_cast<std::size_t>(row) * chunk->stride;
                            auto* output_row = frame.pixels.data() + static_cast<std::size_t>(row) * frame.row_stride;
                            for (std::uint32_t column = 0U; column < width; ++column) {
                                const auto source_offset = static_cast<std::size_t>(column) * 4U;
                                const auto output_offset = source_offset;
                                output_row[output_offset] = source_row[source_offset + 2U];
                                output_row[output_offset + 1U] = source_row[source_offset + 1U];
                                output_row[output_offset + 2U] = source_row[source_offset];
                                output_row[output_offset + 3U] = source_row[source_offset + 3U];
                            }
                        }
                        if (!self->error_) {
                            self->frame_ = std::move(frame);
                            pw_thread_loop_signal(self->loop_, false);
                        }
                    } catch (...) {
                        self->fail_locked("The PipeWire monitor frame could not be retained in memory.");
                    }
                }
            }
        }
    }
    (void)pw_stream_queue_buffer(self->stream_, wrapper);
}

OperationResult<std::monostate> PipeWireScreenCaptureStream::start(FileDescriptor remote_fd,
                                                                   std::uint32_t node_id,
                                                                   std::optional<std::uint64_t> serial,
                                                                   std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    cancellation_ = cancellation;
    static std::once_flag pipewire_initialization;
    std::call_once(pipewire_initialization, [] {
        int argument_count = 0;
        char** arguments = nullptr;
        pw_init(&argument_count, &arguments);
    });
    loop_ = pw_thread_loop_new("nudglet-screen-capture", nullptr);
    if (loop_ == nullptr) {
        return OperationError{OperationErrorCode::unsupported,
                              "The PipeWire screen stream could not create a capture loop."};
    }
    context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0U);
    if (context_ == nullptr) {
        return OperationError{OperationErrorCode::unsupported,
                              "The PipeWire screen stream could not create its portal context."};
    }
    if (pw_thread_loop_start(loop_) < 0) {
        return OperationError{OperationErrorCode::io_error,
                              "The PipeWire screen stream could not start its bounded capture loop."};
    }
    loop_running_ = true;
    pw_thread_loop_lock(loop_);
    core_ = pw_context_connect_fd(context_, remote_fd.release(), nullptr, 0U);
    if (core_ == nullptr) {
        pw_thread_loop_unlock(loop_);
        return OperationError{OperationErrorCode::permission_denied,
                              "The PipeWire portal connection refused the authorized screen stream."};
    }

    auto* properties = pw_properties_new(PW_KEY_MEDIA_TYPE, "Video",
                                         PW_KEY_MEDIA_CATEGORY, "Capture",
                                         PW_KEY_MEDIA_ROLE, "Screen", nullptr);
    if (properties == nullptr) {
        pw_thread_loop_unlock(loop_);
        return OperationError{OperationErrorCode::internal_error,
                              "The PipeWire screen stream properties could not be allocated."};
    }
    std::string target_serial;
    std::uint32_t target_id = node_id;
    if (serial) {
        target_serial = std::to_string(*serial);
        if (pw_properties_set(properties, PW_KEY_TARGET_OBJECT, target_serial.c_str()) < 0) {
            pw_properties_free(properties);
            pw_thread_loop_unlock(loop_);
            return OperationError{OperationErrorCode::internal_error,
                                  "The PipeWire screen stream target could not be selected."};
        }
        target_id = PW_ID_ANY;
    }
    stream_ = pw_stream_new(core_, "Nudglet screen capture", properties);
    if (stream_ == nullptr) {
        pw_thread_loop_unlock(loop_);
        return OperationError{OperationErrorCode::io_error,
                              "The PipeWire screen stream could not be created."};
    }
    static const pw_stream_events events = [] {
        pw_stream_events value{};
        value.version = PW_VERSION_STREAM_EVENTS;
        value.state_changed = &PipeWireScreenCaptureStream::on_state_changed;
        value.param_changed = &PipeWireScreenCaptureStream::on_param_changed;
        value.process = &PipeWireScreenCaptureStream::on_process;
        return value;
    }();
    pw_stream_add_listener(stream_, &stream_listener_, &events, this);

    std::array<std::uint8_t, 1024U> pod_storage{};
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_storage.data(), pod_storage.size());
    const spa_rectangle preferred_size{1280U, 720U};
    const spa_rectangle minimum_size{1U, 1U};
    const spa_rectangle maximum_size{diagnostics::kScrollStitcherMaximumFrameDimension,
                                     diagnostics::kScrollStitcherMaximumFrameDimension};
    const spa_fraction frame_rate{30U, 1U};
    const spa_pod* parameters[1]{};
    parameters[0] = spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
                                                SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
                                                SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                                                SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_BGRA),
                                                SPA_FORMAT_VIDEO_size,
                                                SPA_POD_CHOICE_RANGE_Rectangle(&preferred_size,
                                                                               &minimum_size, &maximum_size),
                                                SPA_FORMAT_VIDEO_framerate,
                                                SPA_POD_Fraction(&frame_rate));
    if (parameters[0] == nullptr ||
        pw_stream_connect(stream_, PW_DIRECTION_INPUT, target_id,
                          static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                                       PW_STREAM_FLAG_MAP_BUFFERS),
                          parameters, 1U) < 0) {
        pw_thread_loop_unlock(loop_);
        return OperationError{OperationErrorCode::io_error,
                              "The authorized PipeWire screen stream could not be connected."};
    }

    const auto wait_limit = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (pw_stream_get_state(stream_, nullptr) != PW_STREAM_STATE_STREAMING && !error_) {
        if (cancellation.stop_requested()) {
            pw_thread_loop_unlock(loop_);
            return cancelled();
        }
        if (std::chrono::steady_clock::now() >= wait_limit) {
            fail_locked("The authorized PipeWire screen stream did not become ready.");
            break;
        }
        timespec deadline{};
        if (pw_thread_loop_get_time(loop_, &deadline, 100 * SPA_NSEC_PER_MSEC) < 0) {
            fail_locked("The PipeWire screen stream could not wait for its first frame.");
            break;
        }
        (void)pw_thread_loop_timed_wait_full(loop_, &deadline);
    }
    auto startup_error = error_;
    pw_thread_loop_unlock(loop_);
    if (startup_error) return *startup_error;
    started_ = true;
    return std::monostate{};
}

OperationResult<diagnostics::OwnedScrollCaptureFrame>
PipeWireScreenCaptureStream::next_frame(std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    if (loop_ == nullptr || !loop_running_ || stream_ == nullptr || !started_) {
        return OperationError{OperationErrorCode::io_error,
                              "The authorized PipeWire screen stream is not active."};
    }
    pw_thread_loop_lock(loop_);
    frame_.reset();
    error_.reset();
    cancellation_ = cancellation;
    const auto wait_limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!frame_ && !error_) {
        if (cancellation.stop_requested()) {
            pw_thread_loop_unlock(loop_);
            return cancelled();
        }
        if (std::chrono::steady_clock::now() >= wait_limit) {
            error_ = OperationError{OperationErrorCode::io_error,
                                    "The PipeWire screen stream did not deliver a frame in time."};
            break;
        }
        timespec deadline{};
        if (pw_thread_loop_get_time(loop_, &deadline, 100 * SPA_NSEC_PER_MSEC) < 0) {
            error_ = OperationError{OperationErrorCode::io_error,
                                    "The PipeWire screen stream could not wait for a frame."};
            break;
        }
        (void)pw_thread_loop_timed_wait_full(loop_, &deadline);
    }
    if (error_) {
        auto error = *error_;
        pw_thread_loop_unlock(loop_);
        return error;
    }
    auto frame = std::move(*frame_);
    frame_.reset();
    pw_thread_loop_unlock(loop_);
    if (cancellation.stop_requested()) return cancelled();
    return frame;
}

void PipeWireScreenCaptureStream::close() noexcept {
    if (closed_) return;
    closed_ = true;
    if (loop_ != nullptr && loop_running_) pw_thread_loop_lock(loop_);
    if (stream_ != nullptr) {
        spa_hook_remove(&stream_listener_);
        (void)pw_stream_disconnect(stream_);
        pw_stream_destroy(stream_);
        stream_ = nullptr;
    }
    if (core_ != nullptr) {
        (void)pw_core_disconnect(core_);
        core_ = nullptr;
    }
    if (context_ != nullptr) {
        pw_context_destroy(context_);
        context_ = nullptr;
    }
    if (loop_ != nullptr && loop_running_) pw_thread_loop_unlock(loop_);
    if (loop_ != nullptr && loop_running_) pw_thread_loop_stop(loop_);
    loop_running_ = false;
    if (loop_ != nullptr) {
        pw_thread_loop_destroy(loop_);
        loop_ = nullptr;
    }
}

OperationResult<std::monostate> PortalPipeWireSession::start(std::stop_token cancellation) {
    if (auto bus_result = connect_to_session_bus(); std::holds_alternative<OperationError>(bus_result)) {
        return std::get<OperationError>(std::move(bus_result));
    }
    auto created_result = invoke_portal_request("CreateSession", nullptr, cancellation);
    if (auto* error = std::get_if<OperationError>(&created_result)) return *error;
    session_path_ = std::get<std::string>(std::move(created_result));
    if (cancellation.stop_requested()) return cancelled();

    auto selected_result = invoke_portal_request("SelectSources", &session_path_, cancellation, nullptr, true);
    if (auto* error = std::get_if<OperationError>(&selected_result)) return *error;
    if (cancellation.stop_requested()) return cancelled();

    const std::string parent_window;
    auto started_result = request_portal("Start", &session_path_, cancellation, &parent_window);
    if (auto* error = std::get_if<OperationError>(&started_result)) return *error;
    MessageHandle started_response(std::get<DBusMessage*>(started_result));
    auto parsed_result = parse_start_response(started_response.get());
    if (auto* error = std::get_if<OperationError>(&parsed_result)) return *error;
    auto [parsed_session, portal_stream] = std::get<std::pair<std::string, PortalStream>>(parsed_result);
    if (parsed_session != session_path_) {
        return OperationError{OperationErrorCode::io_error,
                              "The desktop ScreenCast response changed the active session."};
    }
    auto remote_result = open_pipewire_remote(cancellation);
    if (auto* error = std::get_if<OperationError>(&remote_result)) return *error;
    auto remote_fd = std::get<FileDescriptor>(std::move(remote_result));
    pipewire_ = std::make_unique<PipeWireScreenCaptureStream>();
    auto stream_result = pipewire_->start(std::move(remote_fd), portal_stream.node_id, portal_stream.serial,
                                          cancellation);
    if (auto* error = std::get_if<OperationError>(&stream_result)) {
        pipewire_->close();
        pipewire_.reset();
        return *error;
    }
    started_ = true;
    return std::monostate{};
}

OperationResult<diagnostics::OwnedScrollCaptureFrame>
PortalPipeWireSession::capture_frame(std::stop_token cancellation) {
    if (!started_ || !pipewire_) {
        return OperationError{OperationErrorCode::io_error,
                              "The Wayland ScreenCast stream is not active."};
    }
    return pipewire_->next_frame(cancellation);
}

void PortalPipeWireSession::close_request(std::string_view request_path) noexcept {
    if (connection_ == nullptr || request_path.empty()) return;
    const std::string path(request_path);
    MessageHandle close_call(dbus_message_new_method_call("org.freedesktop.portal.Desktop", path.c_str(),
                                                         "org.freedesktop.portal.Request", "Close"));
    if (close_call.get()) {
        dbus_connection_send(connection_, close_call.get(), nullptr);
        dbus_connection_flush(connection_);
    }
}

void PortalPipeWireSession::close_portal_session() noexcept {
    if (connection_ == nullptr || session_path_.empty()) return;
    MessageHandle close_call(dbus_message_new_method_call("org.freedesktop.portal.Desktop",
                                                         session_path_.c_str(),
                                                         "org.freedesktop.portal.Session", "Close"));
    if (close_call.get()) {
        dbus_connection_send(connection_, close_call.get(), nullptr);
        dbus_connection_flush(connection_);
    }
}

void PortalPipeWireSession::close() noexcept {
    if (closed_) return;
    closed_ = true;
    if (pipewire_) {
        pipewire_->close();
        pipewire_.reset();
    }
    close_portal_session();
    if (connection_ != nullptr) {
        if (filter_installed_) {
            dbus_connection_remove_filter(connection_, &PortalPipeWireSession::filter_message, this);
            filter_installed_ = false;
        }
        if (match_installed_) {
            const char* match = "type='signal',sender='org.freedesktop.portal.Desktop',interface='org.freedesktop.portal.Request',member='Response'";
            DBusError error;
            dbus_error_init(&error);
            dbus_bus_remove_match(connection_, match, &error);
            if (dbus_error_is_set(&error)) dbus_error_free(&error);
            match_installed_ = false;
        }
        dbus_connection_close(connection_);
        dbus_connection_unref(connection_);
        connection_ = nullptr;
    }
}

#endif // NUDGLET_HAS_WAYLAND_SCREENCAST

} // namespace
} // namespace nudglet::platform::linux_capture
