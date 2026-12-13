// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/submission_package_validator.h"

#include <string_view>

namespace nudglet::diagnostics {

// Inspects a local PDF without modifying it. Evidence includes qpdf's parsed encryption state,
// page MediaBox dimensions, embedded-file names, bounded decoded content and nested PDF page-tree
// checks for attachments named as PDFs, and structurally identified signature dictionaries.
// Signature bytes, certificate trust, and cryptographic validity are not checked. A caller-supplied
// user password is limited to 4 KiB and is used only for this in-memory parse; the caller remains
// responsible for wiping its own password buffer. qpdf parsing itself is not interruptible.
[[nodiscard]] OperationResult<SubmissionDocumentFacts>
inspect_submission_pdf_with_qpdf(const std::filesystem::path& file,
                                const SubmissionDocumentInspectionLimits& limits,
                                std::stop_token cancellation = {},
                                std::string_view user_password = {});

} // namespace nudglet::diagnostics
