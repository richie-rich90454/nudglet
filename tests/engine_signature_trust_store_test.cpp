// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/engines/engine_signature_trust_store.h"

#include <catch2/catch_test_macros.hpp>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using namespace nudglet::engines;

class TemporaryDirectory final {
  public:
    TemporaryDirectory() {
        static std::atomic_uint64_t next{};
        path_ = std::filesystem::temp_directory_path() /
                ("nudglet-signature-trust-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
                 std::to_string(next.fetch_add(1U)));
        std::filesystem::create_directories(path_);
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  private:
    std::filesystem::path path_;
};

[[nodiscard]] std::shared_ptr<EVP_PKEY> make_ed25519_key() {
    EVP_PKEY_CTX* context = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
    REQUIRE(context != nullptr);
    REQUIRE(EVP_PKEY_keygen_init(context) == 1);
    EVP_PKEY* raw_key = nullptr;
    REQUIRE(EVP_PKEY_keygen(context, &raw_key) == 1);
    EVP_PKEY_CTX_free(context);
    REQUIRE(raw_key != nullptr);
    return std::shared_ptr<EVP_PKEY>(raw_key, EVP_PKEY_free);
}

void write_public_key(const std::filesystem::path& path, EVP_PKEY* key) {
    BIO* bio = BIO_new(BIO_s_mem());
    REQUIRE(bio != nullptr);
    REQUIRE(PEM_write_bio_PUBKEY(bio, key) == 1);
    char* contents = nullptr;
    const auto size = BIO_get_mem_data(bio, &contents);
    REQUIRE(size > 0);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    REQUIRE(output.good());
    output.write(contents, static_cast<std::streamsize>(size));
    REQUIRE(output.good());
    BIO_free(bio);
}

[[nodiscard]] std::vector<unsigned char> sign(EVP_PKEY* key, std::string_view message) {
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    REQUIRE(context != nullptr);
    REQUIRE(EVP_DigestSignInit(context, nullptr, nullptr, nullptr, key) == 1);
    std::size_t size = 0U;
    REQUIRE(EVP_DigestSign(context, nullptr, &size,
                           reinterpret_cast<const unsigned char*>(message.data()), message.size()) == 1);
    std::vector<unsigned char> signature(size);
    REQUIRE(EVP_DigestSign(context, signature.data(), &size,
                           reinterpret_cast<const unsigned char*>(message.data()), message.size()) == 1);
    signature.resize(size);
    EVP_MD_CTX_free(context);
    return signature;
}

void write_bytes(const std::filesystem::path& path, std::span<const unsigned char> bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    REQUIRE(output.good());
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(output.good());
}

} // namespace

TEST_CASE("engine signature trust is explicit, exact-identity, and session scoped") {
    TemporaryDirectory directory;
    const auto package_path = directory.path() / "engine.zip";
    const auto signature_path = directory.path() / "engine.sig";
    const auto public_key_path = directory.path() / "publisher.pem";
    const std::string package = "bounded local package fixture";
    {
        std::ofstream output(package_path, std::ios::binary | std::ios::trunc);
        REQUIRE(output.good());
        output.write(package.data(), static_cast<std::streamsize>(package.size()));
        REQUIRE(output.good());
    }

    const auto private_key = make_ed25519_key();
    write_public_key(public_key_path, private_key.get());
    const auto signature = sign(private_key.get(), package);
    write_bytes(signature_path, signature);

    EngineSignatureTrustStore trust;
    const auto untrusted = trust.verifier();
    EngineSignatureMetadata metadata{"ed25519-detached-raw-v1", "vendor.example", "release-2026"};
    auto rejected = untrusted(package_path, signature_path, metadata);
    REQUIRE(std::holds_alternative<EngineManagerError>(rejected));
    REQUIRE(std::get<EngineManagerError>(rejected).code == EngineManagerErrorCode::signature_unavailable);

    auto candidate_result = trust.inspect_ed25519_public_key_pem(public_key_path);
    REQUIRE(std::holds_alternative<EngineTrustedPublicKeyCandidate>(candidate_result));
    auto candidate = std::get<EngineTrustedPublicKeyCandidate>(std::move(candidate_result));
    REQUIRE(candidate.valid());
    REQUIRE(candidate.fingerprint_sha256().starts_with("SHA-256:"));
    auto trusted = trust.trust_key_for_session(candidate, metadata.expected_signer, *metadata.expected_key_id);
    REQUIRE(std::holds_alternative<bool>(trusted));
    REQUIRE(std::get<bool>(trusted));

    auto verified = trust.verifier()(package_path, signature_path, metadata);
    REQUIRE(std::holds_alternative<EngineSignatureVerification>(verified));
    REQUIRE(std::get<EngineSignatureVerification>(verified).verified);
    REQUIRE(std::get<EngineSignatureVerification>(verified).signer == metadata.expected_signer);

    const auto conflicting_key = make_ed25519_key();
    const auto conflicting_pem = directory.path() / "different-publisher.pem";
    write_public_key(conflicting_pem, conflicting_key.get());
    auto conflicting_candidate_result = trust.inspect_ed25519_public_key_pem(conflicting_pem);
    REQUIRE(std::holds_alternative<EngineTrustedPublicKeyCandidate>(conflicting_candidate_result));
    auto conflicting_candidate = std::get<EngineTrustedPublicKeyCandidate>(
        std::move(conflicting_candidate_result));
    auto conflict = trust.trust_key_for_session(conflicting_candidate, metadata.expected_signer,
                                                 *metadata.expected_key_id);
    REQUIRE(std::holds_alternative<EngineManagerError>(conflict));
    REQUIRE(std::get<EngineManagerError>(conflict).code == EngineManagerErrorCode::conflict);

    auto wrong_identity = metadata;
    wrong_identity.expected_key_id = "different-key";
    auto identity_rejected = trust.verifier()(package_path, signature_path, wrong_identity);
    REQUIRE(std::holds_alternative<EngineManagerError>(identity_rejected));
    REQUIRE(std::get<EngineManagerError>(identity_rejected).code == EngineManagerErrorCode::signature_unavailable);

    {
        std::ofstream output(package_path, std::ios::binary | std::ios::trunc);
        REQUIRE(output.good());
        output << "modified package";
        REQUIRE(output.good());
    }
    auto tampered = trust.verifier()(package_path, signature_path, metadata);
    REQUIRE(std::holds_alternative<EngineManagerError>(tampered));
    REQUIRE(std::get<EngineManagerError>(tampered).code == EngineManagerErrorCode::integrity_failure);

    auto forgotten = trust.forget_key_for_session(metadata.expected_signer, *metadata.expected_key_id);
    REQUIRE(std::holds_alternative<bool>(forgotten));
    REQUIRE(std::get<bool>(forgotten));
    auto revoked = trust.verifier()(package_path, signature_path, metadata);
    REQUIRE(std::holds_alternative<EngineManagerError>(revoked));
    REQUIRE(std::get<EngineManagerError>(revoked).code == EngineManagerErrorCode::signature_unavailable);

    EngineSignatureTrustStore fresh_session;
    auto not_persisted = fresh_session.verifier()(package_path, signature_path, metadata);
    REQUIRE(std::holds_alternative<EngineManagerError>(not_persisted));
    REQUIRE(std::get<EngineManagerError>(not_persisted).code == EngineManagerErrorCode::signature_unavailable);
}
