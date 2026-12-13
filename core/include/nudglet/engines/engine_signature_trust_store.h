// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/engines/engine_manager.h"

#include <memory>
#include <string>

namespace nudglet::engines {

class EngineTrustedPublicKeyCandidate final {
  public:
    EngineTrustedPublicKeyCandidate() = default;
    [[nodiscard]] const std::string& fingerprint_sha256() const noexcept { return fingerprint_sha256_; }
    [[nodiscard]] bool valid() const noexcept { return static_cast<bool>(key_); }

  private:
    friend class EngineSignatureTrustStore;
    std::shared_ptr<void> key_;
    std::string fingerprint_sha256_;
};

// Session-scoped user trust for local Ed25519 public keys. Trust is bound to the exact signer
// and key ID declared by a locally trusted catalog; it is never persisted or downloaded.
class EngineSignatureTrustStore final {
  public:
    EngineSignatureTrustStore();

    [[nodiscard]] EngineManagerResult<EngineTrustedPublicKeyCandidate>
    inspect_ed25519_public_key_pem(const std::filesystem::path& local_pem_file) const;

    // The caller must first show the candidate fingerprint and obtain explicit user trust.
    [[nodiscard]] EngineManagerResult<bool>
    trust_key_for_session(const EngineTrustedPublicKeyCandidate& candidate,
                          std::string expected_signer, std::string expected_key_id);

    // Revokes only the exact signer/key identity. Existing plans recheck the verifier at execute time.
    [[nodiscard]] EngineManagerResult<bool>
    forget_key_for_session(std::string expected_signer, std::string expected_key_id);

    [[nodiscard]] EngineSignatureVerifier verifier() const;

  private:
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace nudglet::engines
