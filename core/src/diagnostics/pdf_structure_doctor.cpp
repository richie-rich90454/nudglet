// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_structure_doctor.h"

#include <qpdf/Pipeline.hh>
#include <qpdf/Buffer.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFWriter.hh>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::string_view kDescription{"Nudglet PDF Structure Doctor"};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "PDF structure inspection was cancelled."};
}

[[nodiscard]] std::string lowercase_ascii(std::string_view input) {
    std::string output;
    output.reserve(input.size());
    for (const char character : input) {
        const auto byte = static_cast<unsigned char>(character);
        output.push_back(static_cast<char>(byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte));
    }
    return output;
}

[[nodiscard]] PdfStructureFindingKind classify_message(std::string_view message) {
    const auto lower = lowercase_ascii(message);
    if (lower.find("object stream") != std::string::npos || lower.find("objstm") != std::string::npos ||
        lower.find("compressed object") != std::string::npos) {
        return PdfStructureFindingKind::damaged_object_stream;
    }
    if (lower.find("xref") != std::string::npos || lower.find("cross-reference") != std::string::npos ||
        lower.find("cross reference") != std::string::npos || lower.find("file is damaged") != std::string::npos) {
        return PdfStructureFindingKind::broken_xref;
    }
    if (lower.find("dangling") != std::string::npos || lower.find("reference") != std::string::npos ||
        lower.find("object id") != std::string::npos || lower.find("can't find object") != std::string::npos ||
        lower.find("cannot find object") != std::string::npos || lower.find("unable to find object") != std::string::npos ||
        lower.find("object does not exist") != std::string::npos || lower.find("missing object") != std::string::npos ||
        lower.find("page tree") != std::string::npos) {
        return PdfStructureFindingKind::invalid_object_reference;
    }
    if (lower.find("trailer") != std::string::npos || lower.find("/root") != std::string::npos) {
        return PdfStructureFindingKind::broken_trailer;
    }
    if (lower.find("stream") != std::string::npos &&
        (lower.find("length") != std::string::npos || lower.find("endstream") != std::string::npos)) {
        return PdfStructureFindingKind::invalid_stream_length;
    }
    return PdfStructureFindingKind::structural_inconsistency;
}

[[nodiscard]] bool valid_options(const PdfStructureDoctorOptions& options) noexcept {
    return options.maximum_input_bytes > 0U &&
           options.maximum_input_bytes <= kPdfStructureDoctorMaximumInputBytes &&
           options.maximum_output_bytes > 0U &&
           options.maximum_output_bytes <= kPdfStructureDoctorMaximumOutputBytes &&
           options.maximum_objects > 0U && options.maximum_objects <= kPdfStructureDoctorMaximumObjects &&
           options.maximum_warnings > 0U && options.maximum_warnings <= kPdfStructureDoctorMaximumWarnings &&
           options.maximum_findings > 0U && options.maximum_findings <= kPdfStructureDoctorMaximumFindings;
}

void add_finding(PdfStructureDoctorReport& report, const PdfStructureDoctorOptions& options,
                 PdfStructureFindingKind kind, PdfStructureFindingSeverity severity, std::string message,
                 std::uint32_t object_number = 0U) {
    if (message.size() > kPdfStructureDoctorMaximumMessageBytes) {
        message.resize(kPdfStructureDoctorMaximumMessageBytes);
        report.messages_truncated = true;
    }
    if (report.findings.size() >= options.maximum_findings) {
        report.findings_truncated = true;
        return;
    }
    report.findings.push_back({kind, severity, std::move(message), object_number});
}

[[nodiscard]] bool parse_version(std::string_view version, unsigned int& major, unsigned int& minor) noexcept {
    const auto separator = version.find('.');
    if (separator == std::string_view::npos || separator == 0U || separator + 1U >= version.size()) {
        return false;
    }
    const auto major_parse = std::from_chars(version.data(), version.data() + separator, major);
    if (major_parse.ec != std::errc{} || major_parse.ptr != version.data() + separator) {
        return false;
    }
    const auto minor_end = version.find_first_not_of("0123456789", separator + 1U);
    const auto minor_view = version.substr(separator + 1U,
                                           minor_end == std::string_view::npos ? version.size() - separator - 1U
                                                                               : minor_end - separator - 1U);
    if (minor_view.empty()) {
        return false;
    }
    const auto minor_parse = std::from_chars(minor_view.data(), minor_view.data() + minor_view.size(), minor);
    return minor_parse.ec == std::errc{} && minor_parse.ptr == minor_view.data() + minor_view.size();
}

[[nodiscard]] bool supported_version(std::string_view version) noexcept {
    unsigned int major = 0U;
    unsigned int minor = 0U;
    if (!parse_version(version, major, minor)) {
        return false;
    }
    return (major == 1U && minor <= 7U) || (major == 2U && minor == 0U);
}

[[nodiscard]] std::optional<std::string> header_version(std::span<const std::byte> bytes) {
    const auto prefix_size = std::min<std::size_t>(bytes.size(), 1'024U);
    const std::string_view prefix(reinterpret_cast<const char*>(bytes.data()), prefix_size);
    const auto marker = prefix.find("%PDF-");
    if (marker == std::string_view::npos) {
        return std::nullopt;
    }
    const auto start = marker + 5U;
    auto end = start;
    while (end < prefix.size()) {
        const char character = prefix[end];
        if ((character >= '0' && character <= '9') || character == '.') {
            ++end;
        } else {
            break;
        }
    }
    const auto value = prefix.substr(start, end - start);
    unsigned int major = 0U;
    unsigned int minor = 0U;
    if (!parse_version(value, major, minor)) {
        return std::nullopt;
    }
    return std::string(value);
}

[[nodiscard]] std::optional<std::size_t> stream_length(const QPDFObjectHandle& stream,
                                                       std::size_t input_bytes) {
    const auto length = stream.getDict().getKey("/Length");
    long long value = 0;
    if (!length.getValueAsInt(value) || value < 0) {
        return std::nullopt;
    }
    if (static_cast<unsigned long long>(value) > static_cast<unsigned long long>(input_bytes)) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(value);
}

[[nodiscard]] std::optional<PdfStructureFindingKind> trailer_issue(QPDF& pdf) {
    const auto trailer = pdf.getTrailer();
    if (!trailer.isDictionary()) {
        return PdfStructureFindingKind::broken_trailer;
    }
    const auto root = trailer.getKey("/Root");
    if (!root.isDictionary()) {
        return PdfStructureFindingKind::broken_trailer;
    }
    if (!root.hasKey("/Pages")) {
        return PdfStructureFindingKind::structural_inconsistency;
    }
    const auto pages = root.getKey("/Pages");
    if (pages.isNull()) {
        return PdfStructureFindingKind::invalid_object_reference;
    }
    if (!pages.isDictionary()) {
        return PdfStructureFindingKind::structural_inconsistency;
    }
    return std::nullopt;
}

[[nodiscard]] bool valid_trailer_and_catalog(QPDF& pdf) {
    return !trailer_issue(pdf).has_value();
}

class QPDF_DLL_CLASS BoundedMemoryPipeline final : public Pipeline {
  public:
    explicit BoundedMemoryPipeline(std::size_t maximum_bytes) : Pipeline("Nudglet bounded PDF output", nullptr),
                                                                  maximum_bytes_(maximum_bytes) {
        bytes_.reserve(std::min<std::size_t>(maximum_bytes_, 1U * 1024U * 1024U));
    }

    void write(unsigned char const* data, std::size_t length) final {
        if (length == 0U) {
            return;
        }
        if (length > maximum_bytes_ - bytes_.size()) {
            exceeded_limit_ = true;
            throw std::length_error("qpdf output exceeded the configured memory bound");
        }
        const auto* first = reinterpret_cast<const std::byte*>(data);
        bytes_.insert(bytes_.end(), first, first + length);
    }

    void finish() final { finished_ = true; }

    [[nodiscard]] bool exceeded_limit() const noexcept { return exceeded_limit_; }
    [[nodiscard]] bool finished() const noexcept { return finished_; }
    [[nodiscard]] std::vector<std::byte> take_bytes() && { return std::move(bytes_); }

  private:
    std::size_t maximum_bytes_{};
    std::vector<std::byte> bytes_;
    bool exceeded_limit_{};
    bool finished_{};
};

[[nodiscard]] bool validate_repaired_pdf(std::span<const std::byte> bytes,
                                         const PdfStructureDoctorOptions& options,
                                         std::stop_token cancellation) {
    if (bytes.empty() || bytes.size() > options.maximum_output_bytes || cancellation.stop_requested()) {
        return false;
    }
    QPDF pdf;
    pdf.setSuppressWarnings(true);
    pdf.setMaxWarnings(options.maximum_warnings);
    pdf.setAttemptRecovery(false);
    try {
        pdf.processMemoryFile("qpdf repair candidate", reinterpret_cast<const char*>(bytes.data()), bytes.size());
        if (cancellation.stop_requested() || !valid_trailer_and_catalog(pdf) ||
            pdf.getObjectCount() > options.maximum_objects) {
            return false;
        }
        const auto objects = pdf.getAllObjects();
        if (objects.size() > options.maximum_objects) {
            return false;
        }
        std::size_t inspected_raw_stream_bytes = 0U;
        for (const auto& object : objects) {
            if (cancellation.stop_requested()) {
                return false;
            }
            if (object.isStream()) {
                const auto declared_length = stream_length(object, bytes.size());
                if (!declared_length) {
                    return false;
                }
                QPDFObjectHandle stream_object = object;
                const auto raw_data = stream_object.getRawStreamData();
                if (!raw_data || raw_data->getSize() > bytes.size() - inspected_raw_stream_bytes ||
                    raw_data->getSize() != *declared_length) {
                    return false;
                }
                inspected_raw_stream_bytes += raw_data->getSize();
            }
        }
        return pdf.getWarnings().empty();
    } catch (const std::exception&) {
        return false;
    } catch (...) {
        return false;
    }
}

} // namespace

OperationResult<PdfStructureDoctorReport>
inspect_pdf_structure(std::span<const std::byte> pdf_bytes,
                      const PdfStructureDoctorOptions& options,
                      std::stop_token cancellation) {
    if (!valid_options(options) || pdf_bytes.empty() || pdf_bytes.size() > options.maximum_input_bytes) {
        return invalid_input("PDF bytes or structure-doctor limits are outside the supported bounds.");
    }
    if (cancellation.stop_requested()) {
        return cancelled();
    }

    PdfStructureDoctorReport report;
    report.input_bytes = pdf_bytes.size();
    if (const auto version = header_version(pdf_bytes)) {
        report.pdf_version = *version;
        if (!supported_version(report.pdf_version)) {
            report.unsupported_pdf_version = true;
            add_finding(report, options, PdfStructureFindingKind::unsupported_version,
                        PdfStructureFindingSeverity::error,
                        "PDF version " + report.pdf_version + " is outside the supported 1.0 through 2.0 range.");
        }
    }
    if (options.prepare_repair_candidate) {
        report.repair_status = PdfStructureRepairStatus::unsupported;
    }

    QPDF pdf;
    pdf.setSuppressWarnings(true);
    pdf.setMaxWarnings(options.maximum_warnings);
    pdf.setAttemptRecovery(true);
    bool parse_completed = false;
    try {
        pdf.processMemoryFile(kDescription.data(), reinterpret_cast<const char*>(pdf_bytes.data()), pdf_bytes.size());
        parse_completed = true;
    } catch (const std::exception& error) {
        add_finding(report, options, classify_message(error.what()), PdfStructureFindingSeverity::error,
                    std::string("qpdf could not parse the PDF: ") + error.what());
    } catch (...) {
        add_finding(report, options, PdfStructureFindingKind::parser_error, PdfStructureFindingSeverity::error,
                    "qpdf could not parse the PDF because an unclassified library error occurred.");
    }
    if (cancellation.stop_requested()) {
        return cancelled();
    }

    report.parsing_completed = parse_completed;
    bool all_warnings_repairable = true;
    bool encountered_repairable_warning = false;
    bool blocking_structure_issue = !parse_completed || report.unsupported_pdf_version;

    auto warnings = pdf.getWarnings();
    report.qpdf_warning_count = warnings.size();
    if (warnings.size() >= options.maximum_warnings) {
        report.findings_truncated = true;
        blocking_structure_issue = true;
    }
    for (const auto& warning : warnings) {
        if (cancellation.stop_requested()) {
            return cancelled();
        }
        const std::string message = warning.what();
        const auto kind = classify_message(message);
        const bool repairable = kind == PdfStructureFindingKind::broken_xref ||
                                kind == PdfStructureFindingKind::invalid_stream_length;
        encountered_repairable_warning = encountered_repairable_warning || repairable;
        all_warnings_repairable = all_warnings_repairable && repairable;
        blocking_structure_issue = blocking_structure_issue || !repairable;
        add_finding(report, options, kind, PdfStructureFindingSeverity::warning, message);
    }

    if (!parse_completed) {
        report.qpdf_structure_checks_complete = false;
        return report;
    }

    const auto qpdf_version = pdf.getPDFVersion();
    if (!qpdf_version.empty()) {
        report.pdf_version = qpdf_version;
    }
    if (!supported_version(report.pdf_version) && !report.unsupported_pdf_version) {
        report.unsupported_pdf_version = true;
        blocking_structure_issue = true;
        add_finding(report, options, PdfStructureFindingKind::unsupported_version,
                    PdfStructureFindingSeverity::error,
                    "PDF version " + report.pdf_version + " is outside the supported 1.0 through 2.0 range.");
    }

    try {
        report.trailer_checked = true;
        if (const auto issue = trailer_issue(pdf)) {
            blocking_structure_issue = true;
            add_finding(report, options, *issue,
                        PdfStructureFindingSeverity::error,
                        *issue == PdfStructureFindingKind::invalid_object_reference
                            ? "Catalog /Pages resolves to a missing object reference."
                            : "Trailer, catalog, or page-tree root is missing or has an invalid structure.");
        }
        report.indexed_object_count = pdf.getObjectCount();
        if (report.indexed_object_count > options.maximum_objects) {
            blocking_structure_issue = true;
            add_finding(report, options, PdfStructureFindingKind::structural_inconsistency,
                        PdfStructureFindingSeverity::warning,
                        "Object checks were stopped because the indexed object count exceeds the configured limit.");
        } else {
            const auto objects = pdf.getAllObjects();
            report.enumerated_object_count = objects.size();
            report.all_objects_enumerated = objects.size() <= options.maximum_objects;
            report.references_checked = report.all_objects_enumerated;
            report.object_streams_checked = report.all_objects_enumerated;
            report.stream_length_fields_checked = report.all_objects_enumerated;
            if (!report.all_objects_enumerated) {
                blocking_structure_issue = true;
                add_finding(report, options, PdfStructureFindingKind::structural_inconsistency,
                            PdfStructureFindingSeverity::warning,
                            "Object checks were stopped because qpdf enumerated more objects than the configured limit.");
            } else {
                std::size_t inspected_raw_stream_bytes = 0U;
                for (std::size_t index = 0U; index < objects.size(); ++index) {
                    if ((index & 63U) == 0U && cancellation.stop_requested()) {
                        return cancelled();
                    }
                    const auto& object = objects[index];
                    if (!object.isStream()) {
                        continue;
                    }
                    ++report.stream_object_count;
                    const auto dictionary = object.getDict();
                    const auto type = dictionary.getKey("/Type");
                    if (type.isName() && type.getName() == "/ObjStm") {
                        ++report.object_stream_count;
                    }
                    const auto declared_length = stream_length(object, pdf_bytes.size());
                    if (!declared_length) {
                        blocking_structure_issue = true;
                        add_finding(report, options, PdfStructureFindingKind::invalid_stream_length,
                                    PdfStructureFindingSeverity::error,
                                    "Stream /Length is missing, is not a nonnegative integer, or exceeds the PDF size.",
                                    static_cast<std::uint32_t>(std::max(object.getObjectID(), 0)));
                        continue;
                    }
                    QPDFObjectHandle stream_object = object;
                    const auto raw_data = stream_object.getRawStreamData();
                    if (!raw_data || raw_data->getSize() > pdf_bytes.size() - inspected_raw_stream_bytes) {
                        blocking_structure_issue = true;
                        report.stream_length_fields_checked = false;
                        add_finding(report, options, PdfStructureFindingKind::structural_inconsistency,
                                    PdfStructureFindingSeverity::warning,
                                    "Raw stream inspection exceeded the source-byte work bound.",
                                    static_cast<std::uint32_t>(std::max(object.getObjectID(), 0)));
                        break;
                    }
                    inspected_raw_stream_bytes += raw_data->getSize();
                    if (cancellation.stop_requested()) {
                        return cancelled();
                    }
                    if (raw_data->getSize() != *declared_length) {
                        encountered_repairable_warning = true;
                        add_finding(report, options, PdfStructureFindingKind::invalid_stream_length,
                                    PdfStructureFindingSeverity::warning,
                                    "qpdf's recovered raw stream byte count differs from the declared /Length.",
                                    static_cast<std::uint32_t>(std::max(object.getObjectID(), 0)));
                    }
                }
            }
            if (report.enumerated_object_count < report.indexed_object_count) {
                all_warnings_repairable = false;
                blocking_structure_issue = true;
            }
        }
    } catch (const std::exception& error) {
        blocking_structure_issue = true;
        report.references_checked = false;
        report.object_streams_checked = false;
        report.stream_length_fields_checked = false;
        add_finding(report, options, classify_message(error.what()), PdfStructureFindingSeverity::error,
                    std::string("qpdf could not complete object checks: ") + error.what());
    } catch (...) {
        blocking_structure_issue = true;
        report.references_checked = false;
        report.object_streams_checked = false;
        report.stream_length_fields_checked = false;
        add_finding(report, options, PdfStructureFindingKind::structural_inconsistency,
                    PdfStructureFindingSeverity::error,
                    "qpdf could not complete object checks because of an unclassified library error.");
    }

    auto additional_warnings = pdf.getWarnings();
    report.qpdf_warning_count += additional_warnings.size();
    if (report.qpdf_warning_count >= options.maximum_warnings) {
        report.findings_truncated = true;
        blocking_structure_issue = true;
    }
    for (const auto& warning : additional_warnings) {
        if (cancellation.stop_requested()) {
            return cancelled();
        }
        const std::string message = warning.what();
        const auto kind = classify_message(message);
        const bool repairable = kind == PdfStructureFindingKind::broken_xref ||
                                kind == PdfStructureFindingKind::invalid_stream_length;
        encountered_repairable_warning = encountered_repairable_warning || repairable;
        all_warnings_repairable = all_warnings_repairable && repairable;
        blocking_structure_issue = blocking_structure_issue || !repairable;
        add_finding(report, options, kind, PdfStructureFindingSeverity::warning, message);
    }
    report.qpdf_structure_checks_complete = report.parsing_completed && report.trailer_checked &&
                                            report.all_objects_enumerated && report.references_checked &&
                                            report.object_streams_checked && report.stream_length_fields_checked &&
                                            !report.findings_truncated;

    if (!options.prepare_repair_candidate) {
        return report;
    }
    if (cancellation.stop_requested()) {
        return cancelled();
    }
    if (report.qpdf_warning_count == 0U && !encountered_repairable_warning &&
        report.qpdf_structure_checks_complete &&
        !report.unsupported_pdf_version && !blocking_structure_issue) {
        report.repair_status = PdfStructureRepairStatus::no_repair_needed;
        return report;
    }
    if (!report.qpdf_structure_checks_complete || report.unsupported_pdf_version || blocking_structure_issue ||
        !all_warnings_repairable || !encountered_repairable_warning) {
        report.repair_status = PdfStructureRepairStatus::unsupported;
        return report;
    }

    BoundedMemoryPipeline output(options.maximum_output_bytes);
    try {
        QPDFWriter writer(pdf);
        writer.setOutputPipeline(&output);
        writer.write();
    } catch (const std::exception& error) {
        report.repair_status = output.exceeded_limit() ? PdfStructureRepairStatus::candidate_output_limit_exceeded
                                                       : PdfStructureRepairStatus::candidate_failed_validation;
        add_finding(report, options, PdfStructureFindingKind::structural_inconsistency,
                    PdfStructureFindingSeverity::error,
                    std::string("qpdf could not create a bounded repair candidate: ") + error.what());
        return report;
    } catch (...) {
        report.repair_status = output.exceeded_limit() ? PdfStructureRepairStatus::candidate_output_limit_exceeded
                                                       : PdfStructureRepairStatus::candidate_failed_validation;
        add_finding(report, options, PdfStructureFindingKind::structural_inconsistency,
                    PdfStructureFindingSeverity::error,
                    "qpdf could not create a bounded repair candidate because of an unclassified library error.");
        return report;
    }
    if (cancellation.stop_requested()) {
        return cancelled();
    }
    if (output.exceeded_limit()) {
        report.repair_status = PdfStructureRepairStatus::candidate_output_limit_exceeded;
        return report;
    }
    if (!output.finished()) {
        report.repair_status = PdfStructureRepairStatus::candidate_failed_validation;
        add_finding(report, options, PdfStructureFindingKind::structural_inconsistency,
                    PdfStructureFindingSeverity::error,
                    "qpdf did not finish writing the repair candidate.");
        return report;
    }
    auto candidate = std::move(output).take_bytes();
    if (!validate_repaired_pdf(candidate, options, cancellation)) {
        if (cancellation.stop_requested()) {
            return cancelled();
        }
        report.repair_status = PdfStructureRepairStatus::candidate_failed_validation;
        add_finding(report, options, PdfStructureFindingKind::structural_inconsistency,
                    PdfStructureFindingSeverity::error,
                    "The proposed rewrite did not pass an independent qpdf reparse within the configured limits.");
        return report;
    }
    report.repair_status = PdfStructureRepairStatus::candidate_ready;
    report.repair_candidate_pdf = std::move(candidate);
    return report;
}

const char* to_string(PdfStructureFindingKind kind) noexcept {
    switch (kind) {
    case PdfStructureFindingKind::broken_xref: return "broken_xref";
    case PdfStructureFindingKind::damaged_object_stream: return "damaged_object_stream";
    case PdfStructureFindingKind::invalid_object_reference: return "invalid_object_reference";
    case PdfStructureFindingKind::broken_trailer: return "broken_trailer";
    case PdfStructureFindingKind::invalid_stream_length: return "invalid_stream_length";
    case PdfStructureFindingKind::unsupported_version: return "unsupported_version";
    case PdfStructureFindingKind::structural_inconsistency: return "structural_inconsistency";
    case PdfStructureFindingKind::parser_error: return "parser_error";
    }
    return "unknown";
}

const char* to_string(PdfStructureFindingSeverity severity) noexcept {
    switch (severity) {
    case PdfStructureFindingSeverity::information: return "information";
    case PdfStructureFindingSeverity::warning: return "warning";
    case PdfStructureFindingSeverity::error: return "error";
    }
    return "unknown";
}

const char* to_string(PdfStructureRepairStatus status) noexcept {
    switch (status) {
    case PdfStructureRepairStatus::not_requested: return "not_requested";
    case PdfStructureRepairStatus::no_repair_needed: return "no_repair_needed";
    case PdfStructureRepairStatus::unsupported: return "unsupported";
    case PdfStructureRepairStatus::candidate_ready: return "candidate_ready";
    case PdfStructureRepairStatus::candidate_failed_validation: return "candidate_failed_validation";
    case PdfStructureRepairStatus::candidate_output_limit_exceeded: return "candidate_output_limit_exceeded";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
