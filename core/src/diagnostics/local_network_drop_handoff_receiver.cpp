// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/local_network_drop_handoff_receiver.h"

#include <openssl/crypto.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

namespace nudglet::diagnostics {
namespace {

using Clock = std::chrono::system_clock;

class DeadlineCancellation final {
  public:
    DeadlineCancellation(std::stop_token upstream, Clock::time_point deadline)
        : timer_([this, deadline](std::stop_token timer_stop) {
              std::unique_lock lock(mutex_);
              const bool interrupted = condition_.wait_until(lock, timer_stop, deadline, [this] {
                  return source_.stop_requested();
              });
              if (!interrupted && !timer_stop.stop_requested() && Clock::now() >= deadline)
                  source_.request_stop();
          }),
          upstream_(upstream, std::function<void()>([this] {
              source_.request_stop();
              condition_.notify_all();
          })) {}

    DeadlineCancellation(const DeadlineCancellation&) = delete;
    DeadlineCancellation& operator=(const DeadlineCancellation&) = delete;

    ~DeadlineCancellation() {
        timer_.request_stop();
        condition_.notify_all();
    }

    [[nodiscard]] std::stop_token token() const noexcept { return source_.get_token(); }

  private:
    std::stop_source source_;
    std::mutex mutex_;
    std::condition_variable_any condition_;
    std::jthread timer_;
    std::stop_callback<std::function<void()>> upstream_;
};

class Finalizer final {
  public:
    Finalizer(SecureLocalDropSession& session, NativeLocalDropRecordTransport& transport) noexcept
        : session_(&session), transport_(&transport) {}
    Finalizer(const Finalizer&) = delete;
    Finalizer& operator=(const Finalizer&) = delete;
    ~Finalizer() {
        if (session_ != nullptr) session_->cancel();
        if (transport_ != nullptr) transport_->close();
    }

  private:
    SecureLocalDropSession* session_;
    NativeLocalDropRecordTransport* transport_;
};

class DescriptorBoundSink final : public LocalDropStagingSink {
  public:
    DescriptorBoundSink(LocalDropHandoffPayloadDescriptor descriptor,
                        LocalNetworkDropHandoffSinkFactory& factory)
        : descriptor_(std::move(descriptor)), factory_(&factory) {}

    ~DescriptorBoundSink() override { discard(); }

    OperationResult<bool> begin(const LocalDropManifest& manifest) override {
        if (begun_ || committed_ || factory_ == nullptr || !matches(manifest))
            return OperationError{OperationErrorCode::permission_denied,
                                  "The incoming payload did not match the approved offer order."};
        OperationResult<std::unique_ptr<LocalDropStagingSink>> created =
            OperationError{OperationErrorCode::internal_error, "A private receive sink is unavailable."};
        try {
            created = (*factory_)(descriptor_);
        } catch (const std::exception&) {
            return OperationError{OperationErrorCode::io_error, "A private receive sink could not be created."};
        } catch (...) {
            return OperationError{OperationErrorCode::io_error, "A private receive sink could not be created."};
        }
        if (std::holds_alternative<OperationError>(created))
            return OperationError{std::get<OperationError>(created).code,
                                  "A private receive sink could not be created."};
        sink_ = std::get<std::unique_ptr<LocalDropStagingSink>>(std::move(created));
        if (!sink_) return OperationError{OperationErrorCode::internal_error,
                                          "A private receive sink could not be created."};
        OperationResult<bool> started = OperationError{OperationErrorCode::internal_error,
                                                       "A private receive sink could not be started."};
        try {
            started = sink_->begin(manifest);
        } catch (const std::exception&) {
            discard();
            return OperationError{OperationErrorCode::io_error, "A private receive sink could not be started."};
        } catch (...) {
            discard();
            return OperationError{OperationErrorCode::io_error, "A private receive sink could not be started."};
        }
        if (std::holds_alternative<OperationError>(started) || !std::get<bool>(started)) {
            const auto code = std::holds_alternative<OperationError>(started)
                                  ? std::get<OperationError>(started).code
                                  : OperationErrorCode::io_error;
            discard();
            return OperationError{code, "A private receive sink could not be started."};
        }
        begun_ = true;
        return true;
    }

    OperationResult<bool> append(std::span<const std::uint8_t> bytes) override {
        if (!begun_ || committed_ || !sink_)
            return OperationError{OperationErrorCode::invalid_input, "The private receive sink is not active."};
        try {
            auto result = sink_->append(bytes);
            if (std::holds_alternative<OperationError>(result) || !std::get<bool>(result)) {
                const auto code = std::holds_alternative<OperationError>(result)
                                      ? std::get<OperationError>(result).code
                                      : OperationErrorCode::io_error;
                discard();
                return OperationError{code, "The private receive sink could not write the payload."};
            }
            return true;
        } catch (const std::exception&) {
            discard();
            return OperationError{OperationErrorCode::io_error, "The private receive sink could not write the payload."};
        } catch (...) {
            discard();
            return OperationError{OperationErrorCode::io_error, "The private receive sink could not write the payload."};
        }
    }

    OperationResult<bool> commit() override {
        if (!begun_ || committed_ || !sink_)
            return OperationError{OperationErrorCode::invalid_input, "The private receive sink is not active."};
        try {
            auto result = sink_->commit();
            if (std::holds_alternative<OperationError>(result) || !std::get<bool>(result)) {
                const auto code = std::holds_alternative<OperationError>(result)
                                      ? std::get<OperationError>(result).code
                                      : OperationErrorCode::io_error;
                discard();
                return OperationError{code, "The private receive sink could not commit the payload."};
            }
            committed_ = true;
            return true;
        } catch (const std::exception&) {
            discard();
            return OperationError{OperationErrorCode::io_error, "The private receive sink could not commit the payload."};
        } catch (...) {
            discard();
            return OperationError{OperationErrorCode::io_error, "The private receive sink could not commit the payload."};
        }
    }

    void discard() noexcept override {
        if (sink_ && !committed_) sink_->discard();
        if (!committed_) sink_.reset();
    }

  private:
    [[nodiscard]] bool matches(const LocalDropManifest& manifest) const noexcept {
        return manifest.reference_id == descriptor_.reference_id &&
               manifest.payload_kind == descriptor_.payload_kind &&
               manifest.display_name == descriptor_.display_name &&
               manifest.media_type == descriptor_.media_type &&
               manifest.total_bytes == descriptor_.total_bytes &&
               CRYPTO_memcmp(manifest.sha256.data(), descriptor_.sha256.data(), descriptor_.sha256.size()) == 0;
    }

    LocalDropHandoffPayloadDescriptor descriptor_;
    LocalNetworkDropHandoffSinkFactory* factory_{};
    std::unique_ptr<LocalDropStagingSink> sink_;
    bool begun_{};
    bool committed_{};
};

[[nodiscard]] bool session_peer_verified(const SecureLocalDropSession& session) noexcept {
    return session.paired_peer_verified() && session.peer_explicitly_confirmed() && session.encrypted_transport();
}

struct StopReason {
    LocalNetworkDropHandoffReceiveStatus status;
    OperationErrorCode code;
};

[[nodiscard]] std::optional<StopReason> stop_reason(std::stop_token caller,
                                                    std::stop_token effective,
                                                    Clock::time_point deadline,
                                                    SecureLocalDropSession& session) noexcept {
    const auto now = Clock::now();
    if (caller.stop_requested())
        return StopReason{LocalNetworkDropHandoffReceiveStatus::cancelled, OperationErrorCode::cancelled};
    if (now >= deadline || now >= session.expires_at())
        return StopReason{LocalNetworkDropHandoffReceiveStatus::expired, OperationErrorCode::cancelled};
    if (effective.stop_requested())
        return StopReason{LocalNetworkDropHandoffReceiveStatus::cancelled, OperationErrorCode::cancelled};
    return std::nullopt;
}

[[nodiscard]] OperationResult<bool> send_fully(NativeLocalDropRecordTransport& transport,
                                                std::span<const std::uint8_t> record,
                                                std::stop_token cancellation) {
    if (cancellation.stop_requested())
        return OperationError{OperationErrorCode::cancelled, "The handoff was cancelled."};
    try {
        auto sent = transport.send_record(record, cancellation);
        if (std::holds_alternative<OperationError>(sent))
            return OperationError{std::get<OperationError>(sent).code, "The local handoff record could not be sent."};
        if (std::get<std::size_t>(sent) != record.size())
            return OperationError{OperationErrorCode::io_error, "The local handoff record could not be sent completely."};
        return true;
    } catch (const std::exception&) {
        return OperationError{OperationErrorCode::io_error, "The local handoff record could not be sent."};
    } catch (...) {
        return OperationError{OperationErrorCode::io_error, "The local handoff record could not be sent."};
    }
}

[[nodiscard]] OperationResult<LocalDropBytes> receive_record(NativeLocalDropRecordTransport& transport,
                                                              std::stop_token cancellation) {
    if (cancellation.stop_requested())
        return OperationError{OperationErrorCode::cancelled, "The handoff was cancelled."};
    try {
        auto received = transport.receive_record(kLocalDropMaximumEncryptedRecordBytes, cancellation);
        if (std::holds_alternative<OperationError>(received))
            return OperationError{std::get<OperationError>(received).code,
                                  "The local handoff record could not be received."};
        return std::get<LocalDropBytes>(std::move(received));
    } catch (const std::exception&) {
        return OperationError{OperationErrorCode::io_error, "The local handoff record could not be received."};
    } catch (...) {
        return OperationError{OperationErrorCode::io_error, "The local handoff record could not be received."};
    }
}

} // namespace

LocalNetworkDropHandoffReceiveReport receive_local_network_drop_handoff(
    SecureLocalDropSession& session, NativeLocalDropRecordTransport& transport,
    LocalNetworkDropHandoffSinkFactory sink_factory,
    LocalNetworkDropHandoffOfferDecision decision,
    std::stop_token cancellation) {
    Finalizer finalizer(session, transport);
    LocalNetworkDropHandoffReceiveReport report;
    const auto fail = [&report](OperationErrorCode code,
                                LocalNetworkDropHandoffReceiveStatus status =
                                    LocalNetworkDropHandoffReceiveStatus::failed) {
        if (status == LocalNetworkDropHandoffReceiveStatus::failed && code == OperationErrorCode::cancelled)
            status = LocalNetworkDropHandoffReceiveStatus::cancelled;
        report.status = status;
        report.failure_code = code;
        return std::move(report);
    };

    try {
        const auto initial_deadline = session.expires_at();
        DeadlineCancellation session_cancellation(cancellation, initial_deadline);

        if (!sink_factory || !decision) return fail(OperationErrorCode::invalid_input);
        if (cancellation.stop_requested())
            return fail(OperationErrorCode::cancelled, LocalNetworkDropHandoffReceiveStatus::cancelled);
        const auto received_at = Clock::now();
        if (!session.active(received_at))
            return fail(OperationErrorCode::cancelled, LocalNetworkDropHandoffReceiveStatus::expired);
        if (!session_peer_verified(session)) return fail(OperationErrorCode::permission_denied);

        auto encrypted_offer = receive_record(transport, session_cancellation.token());
        if (std::holds_alternative<OperationError>(encrypted_offer)) {
            if (const auto reason = stop_reason(cancellation, session_cancellation.token(), initial_deadline, session))
                return fail(reason->code, reason->status);
            return fail(std::get<OperationError>(encrypted_offer).code);
        }

        LocalDropHandoffOfferReceiver offer_receiver(session);
        auto received_offer = offer_receiver.receive_offer(std::get<LocalDropBytes>(encrypted_offer), Clock::now());
        if (std::holds_alternative<OperationError>(received_offer)) {
            if (const auto reason = stop_reason(cancellation, session_cancellation.token(), initial_deadline, session))
                return fail(reason->code, reason->status);
            return fail(std::get<OperationError>(received_offer).code);
        }
        const auto offer = std::get<LocalDropHandoffOffer>(std::move(received_offer));
        const auto deadline = std::min(initial_deadline, offer.expires_at);
        DeadlineCancellation offer_cancellation(session_cancellation.token(), deadline);

        const auto before_prompt = Clock::now();
        if (!session.active(before_prompt) || before_prompt >= deadline)
            return fail(OperationErrorCode::cancelled, LocalNetworkDropHandoffReceiveStatus::expired);
        if (!session_peer_verified(session)) return fail(OperationErrorCode::permission_denied);

        OperationResult<bool> decision_result =
            OperationError{OperationErrorCode::internal_error, "The receiver decision could not be collected."};
        try {
            decision_result = decision(offer, offer_cancellation.token());
        } catch (const std::exception&) {
            return fail(OperationErrorCode::io_error);
        } catch (...) {
            return fail(OperationErrorCode::io_error);
        }
        if (const auto reason = stop_reason(cancellation, offer_cancellation.token(), deadline, session))
            return fail(reason->code, reason->status);
        if (std::holds_alternative<OperationError>(decision_result))
            return fail(std::get<OperationError>(decision_result).code);

        const bool accept = std::get<bool>(decision_result);
        auto decision_record = offer_receiver.decide(accept, Clock::now());
        if (std::holds_alternative<OperationError>(decision_record)) {
            if (const auto reason = stop_reason(cancellation, offer_cancellation.token(), deadline, session))
                return fail(reason->code, reason->status);
            return fail(std::get<OperationError>(decision_record).code);
        }
        auto decision_sent = send_fully(transport, std::get<LocalDropBytes>(decision_record),
                                        offer_cancellation.token());
        if (std::holds_alternative<OperationError>(decision_sent)) {
            if (const auto reason = stop_reason(cancellation, offer_cancellation.token(), deadline, session))
                return fail(reason->code, reason->status);
            return fail(std::get<OperationError>(decision_sent).code);
        }
        if (!accept) {
            report.status = LocalNetworkDropHandoffReceiveStatus::declined;
            return report;
        }

        for (const auto& descriptor : offer.payloads) {
            if (const auto reason = stop_reason(cancellation, offer_cancellation.token(), deadline, session))
                return fail(reason->code, reason->status);

            DescriptorBoundSink sink(descriptor, sink_factory);
            std::unique_ptr<LocalDropTransferReceiver> receiver;
            try {
                receiver = std::make_unique<LocalDropTransferReceiver>(session, sink);
            } catch (const std::exception&) {
                return fail(OperationErrorCode::internal_error);
            } catch (...) {
                return fail(OperationErrorCode::internal_error);
            }

            LocalDropTransferProgress progress;
            while (true) {
                if (const auto reason = stop_reason(cancellation, offer_cancellation.token(), deadline, session)) {
                    receiver->cancel();
                    sink.discard();
                    return fail(reason->code, reason->status);
                }
                auto record = receive_record(transport, offer_cancellation.token());
                if (std::holds_alternative<OperationError>(record)) {
                    receiver->cancel();
                    sink.discard();
                    if (const auto reason = stop_reason(cancellation, offer_cancellation.token(), deadline, session))
                        return fail(reason->code, reason->status);
                    return fail(std::get<OperationError>(record).code);
                }
                auto next = receiver->receive(std::get<LocalDropBytes>(record), Clock::now());
                if (std::holds_alternative<OperationError>(next)) {
                    receiver->cancel();
                    sink.discard();
                    if (const auto reason = stop_reason(cancellation, offer_cancellation.token(), deadline, session))
                        return fail(reason->code, reason->status);
                    return fail(std::get<OperationError>(next).code);
                }
                progress = std::get<LocalDropTransferProgress>(next);
                if (progress.state == LocalDropTransferState::receiving) continue;
                if (progress.state == LocalDropTransferState::completed) break;
                receiver->cancel();
                sink.discard();
                if (progress.state == LocalDropTransferState::expired)
                    return fail(OperationErrorCode::cancelled, LocalNetworkDropHandoffReceiveStatus::expired);
                if (progress.state == LocalDropTransferState::cancelled)
                    return fail(OperationErrorCode::cancelled, LocalNetworkDropHandoffReceiveStatus::cancelled);
                return fail(OperationErrorCode::permission_denied);
            }

            // The receiver returns completed only after commit() has succeeded. Record the local
            // commit before creating or sending its authenticated receipt so partial outcomes remain
            // visible to the caller if the connection fails at this final step.
            report.committed_payloads.push_back(
                {descriptor.reference_id, descriptor.total_bytes, descriptor.sha256});
            auto receipt = receiver->completion_receipt(Clock::now());
            if (std::holds_alternative<OperationError>(receipt)) {
                if (const auto reason = stop_reason(cancellation, offer_cancellation.token(), deadline, session))
                    return fail(reason->code, reason->status);
                return fail(std::get<OperationError>(receipt).code);
            }
            auto receipt_sent = send_fully(transport, std::get<LocalDropBytes>(receipt),
                                           offer_cancellation.token());
            if (std::holds_alternative<OperationError>(receipt_sent)) {
                if (const auto reason = stop_reason(cancellation, offer_cancellation.token(), deadline, session))
                    return fail(reason->code, reason->status);
                return fail(std::get<OperationError>(receipt_sent).code);
            }
        }

        report.status = LocalNetworkDropHandoffReceiveStatus::completed;
        return report;
    } catch (const std::bad_alloc&) {
        return fail(OperationErrorCode::internal_error);
    } catch (const std::exception&) {
        return fail(OperationErrorCode::internal_error);
    } catch (...) {
        return fail(OperationErrorCode::internal_error);
    }
}

std::string_view to_string(LocalNetworkDropHandoffReceiveStatus status) noexcept {
    switch (status) {
    case LocalNetworkDropHandoffReceiveStatus::completed: return "completed";
    case LocalNetworkDropHandoffReceiveStatus::declined: return "declined";
    case LocalNetworkDropHandoffReceiveStatus::cancelled: return "cancelled";
    case LocalNetworkDropHandoffReceiveStatus::expired: return "expired";
    case LocalNetworkDropHandoffReceiveStatus::failed: return "failed";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
