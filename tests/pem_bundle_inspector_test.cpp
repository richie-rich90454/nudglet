// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pem_bundle_inspector.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::inspect_pem_bundle;
using nudglet::diagnostics::PemBundleBlockKind;
using nudglet::diagnostics::PemBundleFindingKind;
using nudglet::diagnostics::PemBundleInspectorReport;

std::string der(unsigned char tag, std::string_view contents) {
    std::string result;
    result.push_back(static_cast<char>(tag));
    if (contents.size() < 128U) {
        result.push_back(static_cast<char>(contents.size()));
    } else {
        std::vector<unsigned char> length;
        auto remaining = contents.size();
        while (remaining != 0U) {
            length.push_back(static_cast<unsigned char>(remaining & 0xFFU));
            remaining >>= 8U;
        }
        result.push_back(static_cast<char>(0x80U | length.size()));
        for (auto item = length.rbegin(); item != length.rend(); ++item) {
            result.push_back(static_cast<char>(*item));
        }
    }
    result.append(contents);
    return result;
}

std::string oid(std::string_view encoded_arcs) {
    // Test fixtures use the already base-128-encoded contents for the selected OIDs.
    return der(0x06U, encoded_arcs);
}

std::string rsa_algorithm() {
    return der(0x30U, oid(std::string("\x2A\x86\x48\x86\xF7\x0D\x01\x01\x01", 9U)) + der(0x05U, {}));
}

std::string name(std::string_view common_name) {
    const auto attribute = der(0x30U, oid(std::string("\x55\x04\x03", 3U)) + der(0x0CU, common_name));
    return der(0x30U, der(0x31U, attribute));
}

std::string public_key_info() {
    // A minimal RSA public key with a 1024-bit positive modulus and exponent 65537.
    std::string modulus(128U, static_cast<char>(0xA5));
    modulus[0] = static_cast<char>(0x7F);
    const auto rsa_public_key = der(0x30U, der(0x02U, modulus) + der(0x02U, std::string("\x01\x00\x01", 3U)));
    return der(0x30U, rsa_algorithm() + der(0x03U, std::string("\x00", 1U) + rsa_public_key));
}

std::string rsa_private_key() {
    std::string modulus(128U, static_cast<char>(0xA5));
    modulus[0] = static_cast<char>(0x7F);
    const auto integer = [](std::string_view value) { return der(0x02U, value); };
    const std::string marker = "PRIVATE-KEY-CANARY";
    const std::string private_exponent = std::string("\x01", 1U) + marker;
    const auto fields = integer(std::string("\x00", 1U)) + integer(modulus) +
                        integer(std::string("\x01\x00\x01", 3U)) + integer(private_exponent) +
                        integer(std::string("\x01\x03", 2U)) + integer(std::string("\x01\x05", 2U)) +
                        integer(std::string("\x01\x07", 2U)) + integer(std::string("\x01\x09", 2U)) +
                        integer(std::string("\x01\x0B", 2U));
    return der(0x30U, fields);
}

std::string ec_private_key() {
    const std::string p256_oid("\x2A\x86\x48\xCE\x3D\x03\x01\x07", 8U);
    const std::string scalar = std::string("\x01", 1U) + "PRIVATE-KEY-CANARY";
    return der(0x30U, der(0x02U, std::string("\x01", 1U)) + der(0x04U, scalar) +
                          der(0xA0U, der(0x06U, p256_oid)));
}

std::string dsa_private_key() {
    std::string p(128U, static_cast<char>(0xA5));
    p[0] = static_cast<char>(0x7F);
    const auto integer = [](std::string_view value) { return der(0x02U, value); };
    return der(0x30U, integer(std::string("\x00", 1U)) + integer(p) + integer(std::string("\x01\x03", 2U)) +
                          integer(std::string("\x01\x05", 2U)) + integer(std::string("\x01\x07", 2U)) +
                          integer(std::string("\x01\x09", 2U)));
}

std::string pkcs8(std::string_view algorithm_identifier, std::string_view private_key) {
    return der(0x30U, der(0x02U, std::string("\x00", 1U)) + std::string(algorithm_identifier) +
                          der(0x04U, private_key));
}

std::string pkcs8_rsa_private_key() {
    return pkcs8(rsa_algorithm(), rsa_private_key());
}

std::string pkcs8_ec_private_key() {
    const std::string ec_oid("\x2A\x86\x48\xCE\x3D\x02\x01", 7U);
    const std::string p256_oid("\x2A\x86\x48\xCE\x3D\x03\x01\x07", 8U);
    const auto algorithm = der(0x30U, oid(ec_oid) + der(0x06U, p256_oid));
    return pkcs8(algorithm, ec_private_key());
}

std::string pkcs8_dsa_private_key() {
    const std::string dsa_oid("\x2A\x86\x48\xCE\x38\x04\x01", 7U);
    std::string p(128U, static_cast<char>(0xA5));
    p[0] = static_cast<char>(0x7F);
    const auto integer = [](std::string_view value) { return der(0x02U, value); };
    const auto parameters = der(0x30U, integer(p) + integer(std::string("\x01\x03", 2U)) +
                                           integer(std::string("\x01\x05", 2U)));
    const auto algorithm = der(0x30U, oid(dsa_oid) + parameters);
    return pkcs8(algorithm, integer(std::string("\x01\x07", 2U)));
}

std::string san_extension(std::string_view dns_name) {
    const auto san_oid = oid(std::string("\x55\x1D\x11", 3U));
    const auto names = der(0x30U, der(0x82U, dns_name));
    return der(0x30U, san_oid + der(0x04U, names));
}

std::string certificate(std::string_view subject, std::string_view issuer, std::string_view not_after,
                        std::string_view dns_name = {}) {
    const auto validity = der(0x30U, der(0x18U, "20200101000000Z") + der(0x18U, not_after));
    std::string tbs = der(0xA0U, der(0x02U, std::string("\x02", 1U))) + der(0x02U, std::string("\x01", 1U)) +
                      rsa_algorithm() + name(issuer) + validity + name(subject) + public_key_info();
    if (!dns_name.empty()) {
        tbs += der(0xA3U, der(0x30U, san_extension(dns_name)));
    }
    const auto signature = der(0x03U, std::string("\x00\x00", 2U));
    return der(0x30U, der(0x30U, tbs) + rsa_algorithm() + signature);
}

std::string base64(std::string_view input) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    for (std::size_t index = 0U; index < input.size(); index += 3U) {
        const auto remaining = input.size() - index;
        const auto first = static_cast<unsigned char>(input[index]);
        const auto second = remaining > 1U ? static_cast<unsigned char>(input[index + 1U]) : 0U;
        const auto third = remaining > 2U ? static_cast<unsigned char>(input[index + 2U]) : 0U;
        result.push_back(alphabet[first >> 2U]);
        result.push_back(alphabet[((first & 0x03U) << 4U) | (second >> 4U)]);
        result.push_back(remaining > 1U ? alphabet[((second & 0x0FU) << 2U) | (third >> 6U)] : '=');
        result.push_back(remaining > 2U ? alphabet[third & 0x3FU] : '=');
    }
    return result;
}

std::string pem(std::string_view label, std::string_view binary) {
    const auto encoded = base64(binary);
    std::string result = "-----BEGIN " + std::string(label) + "-----\r\n";
    for (std::size_t offset = 0U; offset < encoded.size(); offset += 64U) {
        result.append(encoded.substr(offset, std::min<std::size_t>(64U, encoded.size() - offset)));
        result += "\r\n";
    }
    result += "-----END " + std::string(label) + "-----\r\n";
    return result;
}

PemBundleInspectorReport report_of(const OperationResult<PemBundleInspectorReport>& result) {
    REQUIRE(std::holds_alternative<PemBundleInspectorReport>(result));
    return std::get<PemBundleInspectorReport>(result);
}

OperationError error_of(const OperationResult<PemBundleInspectorReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool has_finding(const PemBundleInspectorReport& report, PemBundleFindingKind kind) {
    return std::any_of(report.findings.begin(), report.findings.end(),
                       [kind](const auto& finding) { return finding.kind == kind; });
}

TEST_CASE("PEM inspector extracts certificate metadata and structural bundle links without trust claims") {
    const auto root = certificate("Root Authority", "Root Authority", "20991231235959Z");
    const auto leaf = certificate("service.example", "Root Authority", "20991231235959Z", "service.example");
    const auto input = pem("CERTIFICATE", leaf) + pem("CERTIFICATE", root);
    const auto original = input;
    const auto report = report_of(inspect_pem_bundle(input));

    CHECK(input == original);
    CHECK(report.input_bytes == input.size());
    CHECK(report.cryptographic_verification_performed == false);
    CHECK(report.trust_evaluation_performed == false);
    CHECK(report.certificate_count == 2U);
    REQUIRE(report.blocks.size() == 2U);
    REQUIRE(report.blocks[0].certificate.has_value());
    CHECK(report.blocks[0].certificate->subject == "CN=service.example");
    CHECK(report.blocks[0].certificate->issuer == "CN=Root Authority");
    CHECK(report.blocks[0].certificate->public_key_algorithm == "RSA");
    CHECK(report.blocks[0].certificate->public_key_bits == 1023U);
    CHECK(report.blocks[0].certificate->not_before == "2020-01-01T00:00:00Z");
    CHECK(report.blocks[0].certificate->not_after == "2099-12-31T23:59:59Z");
    CHECK(report.blocks[0].certificate->expired == false);
    REQUIRE(report.blocks[0].certificate->subject_alt_names.size() == 1U);
    CHECK(report.blocks[0].certificate->subject_alt_names[0] == "DNS:service.example");
    CHECK(report.blocks[0].certificate->unsupported_subject_alt_name_count == 0U);
    REQUIRE(report.certificate_name_links.size() == 1U);
    CHECK(report.certificate_name_links[0].issuer_certificate_index == 1U);
    CHECK(report.certificate_name_links[0].subject_certificate_index == 0U);
    CHECK(report.certificate_name_links[0].issuer_subject_names_match);
    CHECK(report.certificate_name_links[0].note.find("not checked") != std::string::npos);
}

TEST_CASE("PEM inspector recognizes key labels without returning private-key bytes") {
    const std::string secret_marker = "PRIVATE-KEY-CANARY-DO-NOT-RETURN";
    const auto input = pem("PRIVATE KEY", secret_marker) + pem("PUBLIC KEY", public_key_info());
    const auto original = input;
    const auto report = report_of(inspect_pem_bundle(input));

    CHECK(input == original);
    CHECK(report.private_key_count == 1U);
    CHECK(report.public_key_count == 1U);
    REQUIRE(report.blocks.size() == 2U);
    CHECK(report.blocks[0].kind == PemBundleBlockKind::private_key);
    CHECK(report.blocks[0].label == "PRIVATE KEY");
    CHECK(report.blocks[0].encoded_payload_bytes > 0U);
    CHECK(report.blocks[0].base64_valid);
    CHECK(report.blocks[0].decoded_payload_bytes == 0U);
    CHECK_FALSE(report.blocks[0].encrypted_private_key);
    REQUIRE(report.blocks[1].public_key.has_value());
    CHECK(report.blocks[1].public_key->algorithm == "RSA");
    CHECK(report.blocks[1].public_key->key_bits == 1023U);
    for (const auto& finding : report.findings) {
        CHECK(finding.message.find(secret_marker) == std::string::npos);
    }
    CHECK(report.blocks[0].label.find(secret_marker) == std::string::npos);
    CHECK(has_finding(report, PemBundleFindingKind::invalid_der));

    const auto encrypted = report_of(inspect_pem_bundle(pem("ENCRYPTED PRIVATE KEY", "ciphertext")));
    REQUIRE(encrypted.blocks.size() == 1U);
    CHECK(encrypted.blocks[0].kind == PemBundleBlockKind::private_key);
    CHECK(encrypted.blocks[0].encrypted_private_key);

    const auto invalid_tail =
        report_of(inspect_pem_bundle("-----BEGIN PRIVATE KEY-----\nAB==\n-----END PRIVATE KEY-----\n"));
    REQUIRE(invalid_tail.blocks.size() == 1U);
    CHECK_FALSE(invalid_tail.blocks[0].base64_valid);
}

TEST_CASE("PEM inspector reports only type, size, and curve identifier for supported unencrypted private keys") {
    const std::string canary = "PRIVATE-KEY-CANARY";
    const auto input = pem("RSA PRIVATE KEY", rsa_private_key()) +
                       pem("PRIVATE KEY", pkcs8_rsa_private_key()) +
                       pem("EC PRIVATE KEY", ec_private_key()) +
                       pem("PRIVATE KEY", pkcs8_ec_private_key()) +
                       pem("DSA PRIVATE KEY", dsa_private_key()) +
                       pem("PRIVATE KEY", pkcs8_dsa_private_key());
    const auto original = input;
    const auto report = report_of(inspect_pem_bundle(input));

    CHECK(input == original);
    CHECK(report.private_key_count == 6U);
    REQUIRE(report.blocks.size() == 6U);
    for (const auto& block : report.blocks) REQUIRE(block.private_key.has_value());
    for (const auto& block : report.blocks) CHECK(block.decoded_payload_bytes == 0U);
    CHECK(report.blocks[0].private_key->algorithm == "RSA");
    CHECK(report.blocks[1].private_key->algorithm == "RSA");
    CHECK(report.blocks[2].private_key->algorithm == "EC");
    CHECK(report.blocks[3].private_key->algorithm == "EC");
    CHECK(report.blocks[4].private_key->algorithm == "DSA");
    CHECK(report.blocks[5].private_key->algorithm == "DSA");
    CHECK(report.blocks[0].private_key->key_bits == 1023U);
    CHECK(report.blocks[1].private_key->key_bits == 1023U);
    REQUIRE(report.blocks[2].private_key->curve_identifier.has_value());
    CHECK(*report.blocks[2].private_key->curve_identifier == "1.2.840.10045.3.1.7");
    CHECK(report.blocks[2].private_key->key_bits == 256U);
    REQUIRE(report.blocks[3].private_key->curve_identifier.has_value());
    CHECK(*report.blocks[3].private_key->curve_identifier == "1.2.840.10045.3.1.7");
    CHECK(report.blocks[3].private_key->key_bits == 256U);
    CHECK(report.blocks[4].private_key->key_bits == 1023U);
    CHECK(report.blocks[5].private_key->key_bits == 1023U);
    for (const auto& finding : report.findings) {
        CHECK(finding.message.find(canary) == std::string::npos);
    }
    for (const auto& block : report.blocks) {
        CHECK(block.label.find(canary) == std::string::npos);
    }
}

TEST_CASE("PEM inspector leaves encrypted and OpenSSH private-key payloads unsupported") {
    const auto encrypted = report_of(inspect_pem_bundle(pem("ENCRYPTED PRIVATE KEY", "ciphertext")));
    REQUIRE(encrypted.blocks.size() == 1U);
    CHECK(encrypted.blocks[0].encrypted_private_key);
    CHECK_FALSE(encrypted.blocks[0].private_key.has_value());
    CHECK(encrypted.blocks[0].decoded_payload_bytes == 0U);
    CHECK(has_finding(encrypted, PemBundleFindingKind::unsupported_private_key));

    const auto openssh = report_of(inspect_pem_bundle(pem("OPENSSH PRIVATE KEY", "openssh-payload")));
    REQUIRE(openssh.blocks.size() == 1U);
    CHECK_FALSE(openssh.blocks[0].private_key.has_value());
    CHECK(openssh.blocks[0].decoded_payload_bytes == 0U);
    CHECK(has_finding(openssh, PemBundleFindingKind::unsupported_private_key));

    const std::string legacy_encrypted =
        "-----BEGIN RSA PRIVATE KEY-----\nProc-Type: 4,ENCRYPTED\n"
        "DEK-Info: AES-128-CBC,00000000000000000000000000000000\n\n" +
        base64("ciphertext") + "\n-----END RSA PRIVATE KEY-----\n";
    const auto legacy = report_of(inspect_pem_bundle(legacy_encrypted));
    REQUIRE(legacy.blocks.size() == 1U);
    CHECK(legacy.blocks[0].encrypted_private_key);
    CHECK_FALSE(legacy.blocks[0].private_key.has_value());
    CHECK(has_finding(legacy, PemBundleFindingKind::unsupported_private_key));
}

TEST_CASE("PEM inspector detects expired certificates without asserting trust") {
    const auto input = pem("CERTIFICATE", certificate("Old", "Old", "20000101000000Z"));
    const auto report = report_of(inspect_pem_bundle(input));

    REQUIRE(report.blocks.size() == 1U);
    REQUIRE(report.blocks[0].certificate.has_value());
    CHECK(report.blocks[0].certificate->expired == true);
    CHECK(report.trust_evaluation_performed == false);
}

TEST_CASE("PEM inspector reports malformed boundaries, invalid base64, and truncated blocks safely") {
    const std::string input = "-----BEGIN CERTIFICATE-----\n"
                              "%%%\n"
                              "-----END PRIVATE KEY-----\n"
                              "-----BEGIN PUBLIC KEY-----\n"
                              "AQID";
    const auto report = report_of(inspect_pem_bundle(input));

    CHECK(has_finding(report, PemBundleFindingKind::mismatched_boundary));
    CHECK(has_finding(report, PemBundleFindingKind::unterminated_block));
    CHECK(has_finding(report, PemBundleFindingKind::invalid_base64));
    CHECK(report.certificate_count == 0U);
    CHECK(report.public_key_count == 0U);
}

TEST_CASE("PEM inspector flags non-PEM text, unsupported labels, and invalid UTF-8 by byte location") {
    const auto unsupported = report_of(
        inspect_pem_bundle("note\n-----BEGIN CUSTOM OBJECT-----\nAQID\n-----END CUSTOM OBJECT-----\n"));
    CHECK(has_finding(unsupported, PemBundleFindingKind::non_pem_data));
    CHECK(has_finding(unsupported, PemBundleFindingKind::unsupported_label));

    const std::string invalid_utf8("ok\n\xC0\xAF", 5U);
    const auto invalid = report_of(inspect_pem_bundle(invalid_utf8));
    REQUIRE(has_finding(invalid, PemBundleFindingKind::invalid_utf8));
    const auto finding = std::find_if(invalid.findings.begin(), invalid.findings.end(), [](const auto& item) {
        return item.kind == PemBundleFindingKind::invalid_utf8;
    });
    REQUIRE(finding != invalid.findings.end());
    CHECK(finding->byte_offset == 3U);
}

TEST_CASE("PEM inspector rejects oversized input and reports cancellation") {
    const std::string oversized(nudglet::diagnostics::kPemBundleInspectorMaximumInputBytes + 1U, 'x');
    const auto size_error = error_of(inspect_pem_bundle(oversized));
    CHECK(size_error.code == OperationErrorCode::invalid_input);

    std::stop_source source;
    source.request_stop();
    const auto cancelled = error_of(inspect_pem_bundle("-----BEGIN PRIVATE KEY-----\nAQ==\n"
                                                       "-----END PRIVATE KEY-----\n",
                                                       source.get_token()));
    CHECK(cancelled.code == OperationErrorCode::cancelled);
}

TEST_CASE("PEM inspector enforces the per-block size bound") {
    std::string input = "-----BEGIN CERTIFICATE-----\n";
    constexpr std::size_t row_bytes = 64U << 10U;
    const auto rows = nudglet::diagnostics::kPemBundleInspectorMaximumBlockBytes / row_bytes + 1U;
    for (std::size_t row = 0U; row < rows; ++row) {
        input.append(row_bytes, 'A');
        input.push_back('\n');
    }
    input += "\n-----END CERTIFICATE-----\n";
    const auto report = report_of(inspect_pem_bundle(input));
    CHECK(has_finding(report, PemBundleFindingKind::resource_limit));
    REQUIRE(report.blocks.size() == 1U);
    CHECK_FALSE(report.blocks[0].certificate.has_value());
}

TEST_CASE("PEM inspector bounds block and finding collections") {
    std::string many_blocks;
    const auto block_text = pem("PRIVATE KEY", "x");
    for (std::size_t index = 0U; index < nudglet::diagnostics::kPemBundleInspectorMaximumBlocks + 1U;
         ++index) {
        many_blocks += block_text;
    }
    const auto blocks = report_of(inspect_pem_bundle(many_blocks));
    CHECK(blocks.blocks.size() == nudglet::diagnostics::kPemBundleInspectorMaximumBlocks);
    CHECK(blocks.blocks_truncated);

    std::string many_findings;
    for (std::size_t index = 0U; index < nudglet::diagnostics::kPemBundleInspectorMaximumFindings + 1U;
         ++index) {
        many_findings += "outside\n";
    }
    const auto findings = report_of(inspect_pem_bundle(many_findings));
    CHECK(findings.findings.size() == nudglet::diagnostics::kPemBundleInspectorMaximumFindings);
    CHECK(findings.findings_truncated);
}

} // namespace
