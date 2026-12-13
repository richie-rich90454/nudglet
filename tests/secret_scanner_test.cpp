// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/secret_scanner.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::scan_secrets;
using nudglet::diagnostics::SecretScanFinding;
using nudglet::diagnostics::SecretScanKind;
using nudglet::diagnostics::SecretScannerOptions;
using nudglet::diagnostics::SecretScanReport;
using nudglet::diagnostics::SecretScanSeverity;
using nudglet::diagnostics::SecretScanSkipReason;

class TemporaryTree final {
  public:
    TemporaryTree() {
        static std::atomic_uint64_t next_id{};
        const auto base = std::filesystem::temp_directory_path();
        for (std::size_t attempt = 0U; attempt < 100U; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = base / ("nudglet-secret-scan-" + std::to_string(stamp) + "-" +
                            std::to_string(next_id.fetch_add(1U)));
            std::error_code error;
            if (std::filesystem::create_directories(path_, error)) {
                return;
            }
        }
        throw std::filesystem::filesystem_error("Could not create a temporary test tree", path_,
                                                std::make_error_code(std::errc::file_exists));
    }

    ~TemporaryTree() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    void write(std::string_view relative, std::string_view bytes) const {
        const auto file = path_ / std::filesystem::path(relative);
        std::filesystem::create_directories(file.parent_path());
        std::ofstream output(file, std::ios::binary);
        if (!output) {
            throw std::filesystem::filesystem_error("Could not open test file", file,
                                                    std::make_error_code(std::errc::io_error));
        }
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!output) {
            throw std::filesystem::filesystem_error("Could not write test file", file,
                                                    std::make_error_code(std::errc::io_error));
        }
    }

  private:
    std::filesystem::path path_;
};

[[nodiscard]] bool has_finding(const SecretScanReport& report, SecretScanKind kind,
                               std::string_view path = {}) {
    return std::any_of(report.findings.begin(), report.findings.end(), [&](const SecretScanFinding& finding) {
        return finding.kind == kind && (path.empty() || finding.path == path);
    });
}

[[nodiscard]] bool has_skip(const SecretScanReport& report, SecretScanSkipReason reason,
                            std::string_view path = {}) {
    return std::any_of(report.skipped_paths.begin(), report.skipped_paths.end(), [&](const auto& skipped) {
        return skipped.reason == reason && (path.empty() || skipped.path == path);
    });
}

TEST_CASE("Secret Scanner finds common credentials and returns only redacted snippets") {
    TemporaryTree tree;
    const std::string github_token = "ghp_AbCdEf0123456789AbCdEf0123456789";
    const std::string stripe_key = "sk_live_abcdefghijklmnop123456";
    const std::string aws_key = "AKIA1234567890ABCDEF";
    const std::string google_key = "AIza0123456789abcdefghijklmnopqrstuvwxy";
    tree.write("src/settings.json",
               "{\"api_key\":\"" + stripe_key + "\"}\n" + "access_token=" + github_token + "\n" +
                   "aws_access_key_id=" + aws_key + "\n" + "google_key=" + google_key + "\n");

    const auto result = scan_secrets(tree.path());
    REQUIRE(std::holds_alternative<SecretScanReport>(result));
    const auto& report = std::get<SecretScanReport>(result);
    REQUIRE(report.findings.size() >= 4U);
    CHECK(has_finding(report, SecretScanKind::api_key, "src/settings.json"));
    CHECK(has_finding(report, SecretScanKind::access_token, "src/settings.json"));
    CHECK(report.findings[0].line_number == 1U);
    CHECK(report.findings[0].column_number > 0U);
    for (const auto& finding : report.findings) {
        CHECK(finding.path == "src/settings.json");
        CHECK(finding.redacted_snippet.find(stripe_key) == std::string::npos);
        CHECK(finding.redacted_snippet.find(github_token) == std::string::npos);
        CHECK(finding.redacted_snippet.find(aws_key) == std::string::npos);
        CHECK(finding.redacted_snippet.find(google_key) == std::string::npos);
        CHECK(finding.redacted_snippet.find("[REDACTED]") != std::string::npos);
    }
}

TEST_CASE("Secret Scanner recognizes additional widely used token prefixes without leaking them") {
    TemporaryTree tree;
    const std::string npm_token = "npm_0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    const std::string pypi_token = "pypi-0123456789abcdefghijklmnop";
    const std::string gitlab_token = "glpat-0123456789abcdefghijklmnop";
    const std::string docker_token = "dckr_pat_0123456789abcdefghijklmnop";
    const std::string digitalocean_token = "dop_v1_0123456789abcdefghijklmnop";
    tree.write("credentials.env", npm_token + " " + pypi_token + " " + gitlab_token + " " + docker_token +
                                     " " + digitalocean_token + "\n");

    const auto result = scan_secrets(tree.path());
    REQUIRE(std::holds_alternative<SecretScanReport>(result));
    const auto& report = std::get<SecretScanReport>(result);
    CHECK(has_finding(report, SecretScanKind::access_token, "credentials.env"));
    CHECK(has_finding(report, SecretScanKind::api_key, "credentials.env"));
    for (const auto& finding : report.findings) {
        CHECK(finding.redacted_snippet.find(npm_token) == std::string::npos);
        CHECK(finding.redacted_snippet.find(pypi_token) == std::string::npos);
        CHECK(finding.redacted_snippet.find(gitlab_token) == std::string::npos);
        CHECK(finding.redacted_snippet.find(docker_token) == std::string::npos);
        CHECK(finding.redacted_snippet.find(digitalocean_token) == std::string::npos);
    }
}

TEST_CASE("Secret Scanner detects PEM private-key markers without returning key material") {
    TemporaryTree tree;
    tree.write("server.pem", "header\n-----BEGIN RSA PRIVATE KEY-----\n"
                             "MIIEowIBAAKCAQEAsecretKeyMaterialMustNeverBeReturned\n"
                             "-----END RSA PRIVATE KEY-----\nfooter\n");

    const auto result = scan_secrets(tree.path());
    REQUIRE(std::holds_alternative<SecretScanReport>(result));
    const auto& report = std::get<SecretScanReport>(result);
    REQUIRE(report.findings.size() == 1U);
    CHECK(report.findings[0].kind == SecretScanKind::private_key);
    CHECK(report.findings[0].severity == SecretScanSeverity::critical);
    CHECK(report.findings[0].line_number == 2U);
    CHECK(report.findings[0].redacted_snippet == "[REDACTED PRIVATE KEY BLOCK]");
    CHECK(report.findings[0].redacted_snippet.find("BEGIN RSA") == std::string::npos);
    CHECK(report.findings[0].redacted_snippet.find("secretKeyMaterial") == std::string::npos);
}

TEST_CASE("Secret Scanner controls high-entropy findings and suppresses configured fixture values") {
    TemporaryTree tree;
    const std::string entropy_value = "A1b2C3d4E5f6G7h8I9j0K1l2M3n4O5p6";
    tree.write("values.txt", "build_hash=" + entropy_value + "\n" + "api_token=" + entropy_value + "\n" +
                                 "token=change_me\n");

    auto contextual = scan_secrets(tree.path());
    REQUIRE(std::holds_alternative<SecretScanReport>(contextual));
    const auto& contextual_report = std::get<SecretScanReport>(contextual);
    CHECK(contextual_report.findings.size() == 1U);
    CHECK(contextual_report.findings[0].kind == SecretScanKind::access_token);

    SecretScannerOptions relaxed;
    relaxed.require_secret_context = false;
    relaxed.ignored_values.push_back(entropy_value);
    const auto relaxed_result = scan_secrets(tree.path(), relaxed);
    REQUIRE(std::holds_alternative<SecretScanReport>(relaxed_result));
    CHECK(std::get<SecretScanReport>(relaxed_result).findings.empty());

    SecretScannerOptions no_context;
    no_context.require_secret_context = false;
    const auto entropy_result = scan_secrets(tree.path(), no_context);
    REQUIRE(std::holds_alternative<SecretScanReport>(entropy_result));
    CHECK(has_finding(std::get<SecretScanReport>(entropy_result), SecretScanKind::high_entropy));

    SecretScannerOptions strict_threshold;
    strict_threshold.require_secret_context = false;
    strict_threshold.minimum_entropy_bits_per_character = 7.0;
    TemporaryTree entropy_only_tree;
    entropy_only_tree.write("hash.txt", "build_hash=" + entropy_value + "\n");
    const auto strict_result = scan_secrets(entropy_only_tree.path(), strict_threshold);
    REQUIRE(std::holds_alternative<SecretScanReport>(strict_result));
    CHECK(std::get<SecretScanReport>(strict_result).findings.empty());
}

TEST_CASE("Secret Scanner includes base64 padding in context-free entropy candidates") {
    TemporaryTree tree;
    const std::string padded_value = "Q7vN4mX9cR2kL8pT5wB3hD6zJ1==";
    tree.write("payload.txt", "payload=" + padded_value + "\n");

    SecretScannerOptions options;
    options.require_secret_context = false;
    const auto result = scan_secrets(tree.path(), options);
    REQUIRE(std::holds_alternative<SecretScanReport>(result));
    const auto& report = std::get<SecretScanReport>(result);
    CHECK(has_finding(report, SecretScanKind::high_entropy, "payload.txt"));
    for (const auto& finding : report.findings) {
        CHECK(finding.redacted_snippet.find(padded_value) == std::string::npos);
    }
}

TEST_CASE("Secret Scanner reports Unicode codepoint columns and sorts findings deterministically") {
    TemporaryTree tree;
    const std::string first_token = "gho_1234567890abcdefghijklmnopqrstuv";
    const std::string second_token = "ghp_AbCdEf0123456789AbCdEf0123456789";
    tree.write("z.txt", "token=" + second_token + "\n");
    tree.write("a.json", "猫 token=" + first_token + "\n");

    const auto result = scan_secrets(tree.path());
    REQUIRE(std::holds_alternative<SecretScanReport>(result));
    const auto& report = std::get<SecretScanReport>(result);
    REQUIRE(report.findings.size() == 2U);
    CHECK(report.findings[0].path == "a.json");
    CHECK(report.findings[0].line_number == 1U);
    CHECK(report.findings[0].column_number == 9U);
    CHECK(report.findings[1].path == "z.txt");

    const auto repeated = scan_secrets(tree.path());
    REQUIRE(std::holds_alternative<SecretScanReport>(repeated));
    const auto& repeated_report = std::get<SecretScanReport>(repeated);
    REQUIRE(repeated_report.findings.size() == report.findings.size());
    for (std::size_t index = 0U; index < report.findings.size(); ++index) {
        CHECK(repeated_report.findings[index].path == report.findings[index].path);
        CHECK(repeated_report.findings[index].line_number == report.findings[index].line_number);
        CHECK(repeated_report.findings[index].column_number == report.findings[index].column_number);
        CHECK(repeated_report.findings[index].kind == report.findings[index].kind);
        CHECK(repeated_report.findings[index].severity == report.findings[index].severity);
        CHECK(repeated_report.findings[index].redacted_snippet == report.findings[index].redacted_snippet);
    }
}

TEST_CASE("Secret Scanner excludes binary and unsupported files and honors configured names") {
    TemporaryTree tree;
    const std::string token = "ghp_AbCdEf0123456789AbCdEf0123456789";
    tree.write("keep.txt", "token=" + token + "\n");
    tree.write("skip-me.txt", "token=" + token + "\n");
    tree.write("image.txt", std::string("token=") + token + '\0');
    tree.write("archive.png", "token=" + token + "\n");
    tree.write(".git/config", "token=" + token + "\n");
    tree.write(".aws/credentials", "token=" + token + "\n");
    tree.write("private-secrets/local.txt", "token=" + token + "\n");

    SecretScannerOptions options;
    options.excluded_file_names.push_back("skip-me.txt");
    options.excluded_directory_names.push_back("private-secrets");
    const auto result = scan_secrets(tree.path(), options);
    REQUIRE(std::holds_alternative<SecretScanReport>(result));
    const auto& report = std::get<SecretScanReport>(result);
    REQUIRE(report.findings.size() == 1U);
    CHECK(report.findings[0].path == "keep.txt");
    CHECK(has_skip(report, SecretScanSkipReason::excluded_name, "skip-me.txt"));
    CHECK(has_skip(report, SecretScanSkipReason::binary_file, "image.txt"));
    CHECK(has_skip(report, SecretScanSkipReason::unsupported_file_type, "archive.png"));
    CHECK(has_skip(report, SecretScanSkipReason::excluded_name, ".git"));
    CHECK(has_skip(report, SecretScanSkipReason::excluded_name, ".aws"));
    CHECK(has_skip(report, SecretScanSkipReason::excluded_name, "private-secrets"));
}

TEST_CASE("Secret Scanner applies directory exclusions only to directories") {
    TemporaryTree tree;
    const std::string token = "ghp_AbCdEf0123456789AbCdEf0123456789";
    tree.write("same-name.txt", "token=" + token + "\n");
    tree.write("nested/same-name.txt/ignored.txt", "token=" + token + "\n");

    SecretScannerOptions options;
    options.excluded_directory_names.push_back("same-name.txt");
    const auto result = scan_secrets(tree.path(), options);
    REQUIRE(std::holds_alternative<SecretScanReport>(result));
    const auto& report = std::get<SecretScanReport>(result);
    REQUIRE(report.findings.size() == 1U);
    CHECK(report.findings[0].path == "same-name.txt");
    CHECK(has_skip(report, SecretScanSkipReason::excluded_name, "nested/same-name.txt"));
}

TEST_CASE("Secret Scanner enforces traversal, file, and result bounds") {
    TemporaryTree tree;
    const std::string token = "ghp_AbCdEf0123456789AbCdEf0123456789";
    tree.write("a.txt", "token=" + token + "\n");
    tree.write("b.txt", "token=" + token + "\n");
    tree.write("large.txt", std::string(64U, 'x') + "\n");

    SecretScannerOptions limited;
    limited.maximum_files = 1U;
    const auto file_limited = scan_secrets(tree.path(), limited);
    REQUIRE(std::holds_alternative<SecretScanReport>(file_limited));
    CHECK(std::get<SecretScanReport>(file_limited).scanned_file_count == 1U);
    CHECK(std::get<SecretScanReport>(file_limited).traversal_truncated);

    SecretScannerOptions findings_limited;
    findings_limited.maximum_findings = 1U;
    const auto finding_limit = scan_secrets(tree.path(), findings_limited);
    REQUIRE(std::holds_alternative<SecretScanReport>(finding_limit));
    CHECK(std::get<SecretScanReport>(finding_limit).findings.size() == 1U);
    CHECK(std::get<SecretScanReport>(finding_limit).findings_truncated);
    CHECK(std::get<SecretScanReport>(finding_limit).traversal_truncated);

    SecretScannerOptions too_small;
    too_small.maximum_file_bytes = 32U;
    const auto file_size_limited = scan_secrets(tree.path(), too_small);
    REQUIRE(std::holds_alternative<SecretScanReport>(file_size_limited));
    CHECK(has_skip(std::get<SecretScanReport>(file_size_limited), SecretScanSkipReason::file_too_large));

    SecretScannerOptions result_limited;
    result_limited.maximum_result_bytes = 64U;
    const auto result_size_limited = scan_secrets(tree.path(), result_limited);
    REQUIRE(std::holds_alternative<SecretScanReport>(result_size_limited));
    CHECK(std::get<SecretScanReport>(result_size_limited).result_truncated);
}

TEST_CASE("Secret Scanner enforces total-byte, directory-entry, and depth limits") {
    TemporaryTree tree;
    const std::string token = "ghp_AbCdEf0123456789AbCdEf0123456789";
    tree.write("a.txt", "token=" + token + "\n");
    tree.write("nested/secret.txt", "token=" + token + "\n");
    tree.write("z.txt", "plain text\n");

    SecretScannerOptions depth_limited;
    depth_limited.maximum_depth = 0U;
    const auto depth_result = scan_secrets(tree.path(), depth_limited);
    REQUIRE(std::holds_alternative<SecretScanReport>(depth_result));
    CHECK(has_skip(std::get<SecretScanReport>(depth_result), SecretScanSkipReason::depth_limit, "nested"));

    SecretScannerOptions entry_limited;
    entry_limited.maximum_directory_entries = 1U;
    const auto entry_result = scan_secrets(tree.path(), entry_limited);
    REQUIRE(std::holds_alternative<SecretScanReport>(entry_result));
    CHECK(std::get<SecretScanReport>(entry_result).directory_entries_seen == 1U);
    CHECK(std::get<SecretScanReport>(entry_result).traversal_truncated);

    SecretScannerOptions byte_limited;
    byte_limited.maximum_total_bytes = 16U;
    const auto byte_result = scan_secrets(tree.path(), byte_limited);
    REQUIRE(std::holds_alternative<SecretScanReport>(byte_result));
    CHECK(std::get<SecretScanReport>(byte_result).traversal_truncated);
    CHECK(std::get<SecretScanReport>(byte_result).scanned_bytes <= byte_limited.maximum_total_bytes);
}

TEST_CASE("Secret Scanner does not traverse symbolic links") {
    TemporaryTree tree;
    const auto outside = tree.path().parent_path() / (tree.path().filename().string() + "-outside.txt");
    {
        std::ofstream output(outside, std::ios::binary);
        output << "token=ghp_AbCdEf0123456789AbCdEf0123456789\n";
    }
    std::error_code error;
    std::filesystem::create_symlink(outside, tree.path() / "linked.txt", error);
    if (error) {
        std::error_code cleanup_error;
        std::filesystem::remove(outside, cleanup_error);
        SUCCEED("The current platform or account does not permit creating a symlink.");
        return;
    }
    const auto result = scan_secrets(tree.path());
    std::error_code cleanup_error;
    std::filesystem::remove(outside, cleanup_error);
    REQUIRE(std::holds_alternative<SecretScanReport>(result));
    const auto& report = std::get<SecretScanReport>(result);
    CHECK(report.findings.empty());
    CHECK(has_skip(report, SecretScanSkipReason::symbolic_link, "linked.txt"));
}

TEST_CASE("Secret Scanner does not recurse through symbolic directory links") {
    TemporaryTree tree;
    const std::string token = "ghp_AbCdEf0123456789AbCdEf0123456789";
    tree.write("target/secret.txt", "token=" + token + "\n");
    std::error_code error;
    std::filesystem::create_directory_symlink(tree.path() / "target", tree.path() / "linked-dir", error);
    if (error) {
        SUCCEED("The current platform or account does not permit creating a directory symlink.");
        return;
    }

    const auto result = scan_secrets(tree.path());
    REQUIRE(std::holds_alternative<SecretScanReport>(result));
    const auto& report = std::get<SecretScanReport>(result);
    REQUIRE(report.findings.size() == 1U);
    CHECK(report.findings[0].path == "target/secret.txt");
    CHECK(has_skip(report, SecretScanSkipReason::symbolic_link, "linked-dir"));

    std::error_code root_link_error;
    const auto root_alias = tree.path() / "root-alias";
    std::filesystem::create_directory_symlink(tree.path() / "target", root_alias, root_link_error);
    if (!root_link_error) {
        const auto root_result = scan_secrets(root_alias);
        REQUIRE(std::holds_alternative<OperationError>(root_result));
        CHECK(std::get<OperationError>(root_result).code == OperationErrorCode::invalid_input);
    }
}

TEST_CASE("Secret Scanner reports invalid UTF-8 and cancellation safely") {
    TemporaryTree tree;
    tree.write("invalid.txt", std::string("text ") + static_cast<char>(0xFF) +
                                  " token=ghp_AbCdEf0123456789AbCdEf0123456789\n");
    const auto invalid_result = scan_secrets(tree.path());
    REQUIRE(std::holds_alternative<SecretScanReport>(invalid_result));
    CHECK(has_skip(std::get<SecretScanReport>(invalid_result), SecretScanSkipReason::invalid_utf8,
                   "invalid.txt"));

    std::stop_source stopped;
    stopped.request_stop();
    const auto cancelled = scan_secrets(tree.path(), {}, stopped.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(std::get<OperationError>(cancelled).code == OperationErrorCode::cancelled);
}

#if !defined(_WIN32)
TEST_CASE("Secret Scanner percent-encodes invalid path bytes and preserves valid UTF-8") {
    TemporaryTree tree;
    std::string directory_name = "bad_";
    directory_name.push_back(static_cast<char>(0xFF));
    directory_name += "_猫";
    const auto directory = tree.path() / std::filesystem::path(directory_name);
    std::filesystem::create_directories(directory);
    const auto file = directory / "secret.txt";
    {
        std::ofstream output(file, std::ios::binary);
        REQUIRE(output.good());
        output << "token=ghp_AbCdEf0123456789AbCdEf0123456789\n";
        REQUIRE(output.good());
    }

    const auto result = scan_secrets(tree.path());
    REQUIRE(std::holds_alternative<SecretScanReport>(result));
    const auto& report = std::get<SecretScanReport>(result);
    REQUIRE(report.findings.size() == 1U);
    CHECK(report.findings[0].path == "bad_%FF_猫/secret.txt");
}
#endif

TEST_CASE("Secret Scanner rejects invalid roots and out-of-range limits") {
    TemporaryTree tree;
    SecretScannerOptions invalid;
    invalid.maximum_file_bytes = 0U;
    const auto invalid_options = scan_secrets(tree.path(), invalid);
    REQUIRE(std::holds_alternative<OperationError>(invalid_options));
    CHECK(std::get<OperationError>(invalid_options).code == OperationErrorCode::invalid_input);

    const auto missing_root = scan_secrets(tree.path() / "missing");
    REQUIRE(std::holds_alternative<OperationError>(missing_root));
    CHECK(std::get<OperationError>(missing_root).code == OperationErrorCode::invalid_input);
}

} // namespace
