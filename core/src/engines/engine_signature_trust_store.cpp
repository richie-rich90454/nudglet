// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/engines/engine_signature_trust_store.h"

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::engines {
namespace {

constexpr std::size_t kMaximumPublicKeyFileBytes = 64U << 10U;
constexpr std::size_t kMaximumSignatureBytes = 64U;
constexpr std::size_t kMaximumSignedPackageBytes = 128U << 20U;
constexpr std::size_t kMaximumKeyIdentityBytes = 512U;

[[nodiscard]] EngineManagerError failure(EngineManagerErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] bool identity_text_valid(std::string_view text) noexcept {
    return !text.empty() && text.size() <= kMaximumKeyIdentityBytes &&
           text.find('\0') == std::string_view::npos &&
           std::none_of(text.begin(), text.end(), [](unsigned char value) {
               return value < 0x20U || value == 0x7fU;
           });
}

[[nodiscard]] std::string hex_lower(std::span<const unsigned char> bytes) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2U);
    for (const auto byte : bytes) {
        result.push_back(digits[byte >> 4U]);
        result.push_back(digits[byte & 0x0fU]);
    }
    return result;
}

[[nodiscard]] std::optional<std::vector<unsigned char>> read_stable_regular_file(
    const std::filesystem::path& path, std::size_t maximum_bytes, bool allow_empty,
    std::string_view label, std::string& error) {
    if (!path.is_absolute()) {
        error = std::string(label) + " path must be absolute.";
        return std::nullopt;
    }
#if defined(_WIN32)
    const auto handle = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT |
                                          FILE_FLAG_SEQUENTIAL_SCAN,
                                      nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        error = std::string(label) + " could not be opened as a local file.";
        return std::nullopt;
    }
    BY_HANDLE_FILE_INFORMATION before{};
    if (!::GetFileInformationByHandle(handle, &before) ||
        (before.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0U) {
        ::CloseHandle(handle);
        error = std::string(label) + " must be an ordinary non-reparse file.";
        return std::nullopt;
    }
    const auto size = (static_cast<std::uint64_t>(before.nFileSizeHigh) << 32U) | before.nFileSizeLow;
    if (size > maximum_bytes || (!allow_empty && size == 0U)) {
        ::CloseHandle(handle);
        error = std::string(label) + " is empty or exceeds its configured byte limit.";
        return std::nullopt;
    }
    std::vector<unsigned char> bytes(static_cast<std::size_t>(size));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD count = 0U;
        if (!::ReadFile(handle, bytes.data() + offset, request, &count, nullptr) || count == 0U) {
            ::CloseHandle(handle);
            error = std::string(label) + " changed or ended while being read.";
            return std::nullopt;
        }
        offset += count;
    }
    unsigned char extra{};
    DWORD extra_count = 0U;
    BY_HANDLE_FILE_INFORMATION after{};
    const bool stable = ::ReadFile(handle, &extra, 1U, &extra_count, nullptr) && extra_count == 0U &&
                        ::GetFileInformationByHandle(handle, &after) && before.nFileSizeHigh == after.nFileSizeHigh &&
                        before.nFileSizeLow == after.nFileSizeLow &&
                        before.ftLastWriteTime.dwHighDateTime == after.ftLastWriteTime.dwHighDateTime &&
                        before.ftLastWriteTime.dwLowDateTime == after.ftLastWriteTime.dwLowDateTime;
    ::CloseHandle(handle);
    if (!stable) {
        error = std::string(label) + " changed while being read.";
        return std::nullopt;
    }
    return bytes;
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (descriptor < 0) {
        error = std::string(label) + " could not be opened as a non-symlink local file.";
        return std::nullopt;
    }
    struct stat before{};
    if (::fstat(descriptor, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size < 0 ||
        static_cast<std::uintmax_t>(before.st_size) > maximum_bytes ||
        (!allow_empty && before.st_size == 0)) {
        ::close(descriptor);
        error = std::string(label) + " must be an ordinary file within its byte limit.";
        return std::nullopt;
    }
    std::vector<unsigned char> bytes(static_cast<std::size_t>(before.st_size));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = ::read(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ::close(descriptor);
            error = std::string(label) + " changed or ended while being read.";
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(count);
    }
    unsigned char extra{};
    ssize_t extra_count{};
    do {
        extra_count = ::read(descriptor, &extra, 1U);
    } while (extra_count < 0 && errno == EINTR);
    struct stat after{};
    bool stable = extra_count == 0 && ::fstat(descriptor, &after) == 0 && before.st_dev == after.st_dev &&
                  before.st_ino == after.st_ino && before.st_size == after.st_size &&
                  before.st_mtime == after.st_mtime && before.st_ctime == after.st_ctime;
#if defined(__APPLE__)
    stable = stable && before.st_mtimespec.tv_nsec == after.st_mtimespec.tv_nsec &&
             before.st_ctimespec.tv_nsec == after.st_ctimespec.tv_nsec;
#else
    stable = stable && before.st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
             before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
#endif
    ::close(descriptor);
    if (!stable) {
        error = std::string(label) + " changed while being read.";
        return std::nullopt;
    }
    return bytes;
#endif
}

[[nodiscard]] std::shared_ptr<EVP_PKEY> load_ed25519_public_key(std::span<const unsigned char> pem,
                                                                std::string& fingerprint,
                                                                std::string& error) {
    if (pem.empty() || pem.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        error = "The PEM public key is empty or too large.";
        return {};
    }
    BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    if (bio == nullptr) {
        error = "The PEM public key could not be parsed safely.";
        return {};
    }
    EVP_PKEY* raw_key = PEM_read_bio_PUBKEY(bio, nullptr, nullptr, nullptr);
    if (raw_key == nullptr || EVP_PKEY_base_id(raw_key) != EVP_PKEY_ED25519) {
        EVP_PKEY_free(raw_key);
        BIO_free(bio);
        error = "Only an Ed25519 SubjectPublicKeyInfo PEM key is supported.";
        return {};
    }
    char* remaining = nullptr;
    const auto remaining_size = BIO_get_mem_data(bio, &remaining);
    const bool trailing_is_whitespace = remaining_size >= 0 &&
        (remaining_size == 0 || (remaining != nullptr && std::all_of(remaining, remaining + remaining_size, [](unsigned char value) {
            return value == ' ' || value == '\t' || value == '\r' || value == '\n';
        })));
    BIO_free(bio);
    if (!trailing_is_whitespace) {
        EVP_PKEY_free(raw_key);
        error = "The PEM file must contain exactly one public key.";
        return {};
    }
    const int der_size = i2d_PUBKEY(raw_key, nullptr);
    if (der_size <= 0 || static_cast<std::size_t>(der_size) > 16U << 10U) {
        EVP_PKEY_free(raw_key);
        error = "The public-key fingerprint could not be computed.";
        return {};
    }
    std::vector<unsigned char> der(static_cast<std::size_t>(der_size));
    unsigned char* der_cursor = der.data();
    if (i2d_PUBKEY(raw_key, &der_cursor) != der_size) {
        EVP_PKEY_free(raw_key);
        error = "The public-key fingerprint could not be computed.";
        return {};
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0U;
    if (EVP_Digest(der.data(), der.size(), digest.data(), &digest_size, EVP_sha256(), nullptr) != 1 ||
        digest_size != 32U) {
        EVP_PKEY_free(raw_key);
        error = "The public-key fingerprint could not be computed.";
        return {};
    }
    fingerprint = "SHA-256:" + hex_lower(std::span<const unsigned char>{digest.data(), digest_size});
    return std::shared_ptr<EVP_PKEY>(raw_key, EVP_PKEY_free);
}

} // namespace

struct EngineSignatureTrustStore::State final {
    std::mutex mutex;
    std::map<std::pair<std::string, std::string>, std::shared_ptr<EVP_PKEY>> trusted_ed25519_keys;
};

EngineSignatureTrustStore::EngineSignatureTrustStore() : state_(std::make_shared<State>()) {}

EngineManagerResult<EngineTrustedPublicKeyCandidate>
EngineSignatureTrustStore::inspect_ed25519_public_key_pem(const std::filesystem::path& local_pem_file) const {
    std::string read_error;
    auto bytes = read_stable_regular_file(local_pem_file, kMaximumPublicKeyFileBytes, false,
                                          "The selected public key", read_error);
    if (!bytes) return failure(EngineManagerErrorCode::invalid_request, std::move(read_error));
    std::string fingerprint;
    std::string parse_error;
    auto key = load_ed25519_public_key(*bytes, fingerprint, parse_error);
    if (!key) return failure(EngineManagerErrorCode::invalid_request, std::move(parse_error));
    EngineTrustedPublicKeyCandidate candidate;
    candidate.key_ = std::move(key);
    candidate.fingerprint_sha256_ = std::move(fingerprint);
    return candidate;
}

EngineManagerResult<bool> EngineSignatureTrustStore::trust_key_for_session(
    const EngineTrustedPublicKeyCandidate& candidate, std::string expected_signer, std::string expected_key_id) {
    if (!candidate.key_ || !identity_text_valid(expected_signer) || !identity_text_valid(expected_key_id) ||
        expected_signer.size() > kMaximumKeyIdentityBytes || expected_key_id.size() > 256U) {
        return failure(EngineManagerErrorCode::invalid_request,
                       "A valid inspected public key and exact catalog signer/key ID are required.");
    }
    auto* key = static_cast<EVP_PKEY*>(candidate.key_.get());
    if (key == nullptr || EVP_PKEY_base_id(key) != EVP_PKEY_ED25519) {
        return failure(EngineManagerErrorCode::invalid_request, "The selected public key is not Ed25519.");
    }
    std::lock_guard lock(state_->mutex);
    const auto identity = std::make_pair(std::move(expected_signer), std::move(expected_key_id));
    const auto found = state_->trusted_ed25519_keys.find(identity);
    if (found != state_->trusted_ed25519_keys.end()) {
        if (EVP_PKEY_eq(found->second.get(), key) == 1) return true;
        return failure(EngineManagerErrorCode::conflict,
                       "A different Ed25519 key is already trusted for this signer and key ID in this session.");
    }
    std::shared_ptr<EVP_PKEY> retained_key(candidate.key_, key);
    state_->trusted_ed25519_keys.emplace(identity, std::move(retained_key));
    return true;
}

EngineManagerResult<bool> EngineSignatureTrustStore::forget_key_for_session(
    std::string expected_signer, std::string expected_key_id) {
    if (!identity_text_valid(expected_signer) || !identity_text_valid(expected_key_id) ||
        expected_key_id.size() > 256U) {
        return failure(EngineManagerErrorCode::invalid_request,
                       "A valid exact catalog signer and key ID are required to revoke session trust.");
    }
    std::lock_guard lock(state_->mutex);
    return state_->trusted_ed25519_keys.erase(std::make_pair(std::move(expected_signer),
                                                              std::move(expected_key_id))) != 0U;
}

EngineSignatureVerifier EngineSignatureTrustStore::verifier() const {
    const auto state = state_;
    return [state](const std::filesystem::path& artifact, const std::filesystem::path& detached_signature,
                   const EngineSignatureMetadata& metadata) -> EngineManagerResult<EngineSignatureVerification> {
        if (metadata.format != "ed25519-detached-raw-v1" || !metadata.expected_key_id) {
            return failure(EngineManagerErrorCode::signature_unavailable,
                           "Only Ed25519 raw detached signatures with an exact catalog key ID are supported.");
        }
        std::shared_ptr<EVP_PKEY> trusted_key;
        {
            std::lock_guard lock(state->mutex);
            const auto found = state->trusted_ed25519_keys.find(
                std::make_pair(metadata.expected_signer, *metadata.expected_key_id));
            if (found == state->trusted_ed25519_keys.end()) {
                return failure(EngineManagerErrorCode::signature_unavailable,
                               "No public key is explicitly trusted for this catalog signer and key ID in this session.");
            }
            trusted_key = found->second;
        }
        std::string read_error;
        auto signature = read_stable_regular_file(detached_signature, kMaximumSignatureBytes, false,
                                                  "The detached signature", read_error);
        if (!signature || signature->size() != kMaximumSignatureBytes) {
            return failure(EngineManagerErrorCode::integrity_failure,
                           signature ? "The Ed25519 detached signature must contain exactly 64 bytes."
                                     : std::move(read_error));
        }
        auto package = read_stable_regular_file(artifact, kMaximumSignedPackageBytes, false,
                                               "The signed package", read_error);
        if (!package) return failure(EngineManagerErrorCode::integrity_failure, std::move(read_error));
        EVP_MD_CTX* context = EVP_MD_CTX_new();
        if (context == nullptr) {
            return failure(EngineManagerErrorCode::internal_error, "The signature verifier could not allocate its bounded context.");
        }
        const bool initialized = EVP_DigestVerifyInit(context, nullptr, nullptr, nullptr, trusted_key.get()) == 1;
        const int verification = initialized
            ? EVP_DigestVerify(context, signature->data(), signature->size(), package->data(), package->size())
            : -1;
        EVP_MD_CTX_free(context);
        if (verification != 1) {
            return failure(EngineManagerErrorCode::integrity_failure,
                           "The package signature is invalid for the explicitly trusted Ed25519 key.");
        }
        return EngineSignatureVerification{true, metadata.expected_signer,
                                           "Verified with the session-trusted Ed25519 public-key fingerprint."};
    };
}

} // namespace nudglet::engines
