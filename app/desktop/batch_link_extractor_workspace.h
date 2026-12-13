// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/batch_link_extractor.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <stop_token>
#include <string_view>
#include <vector>

class Fl_Tabs;

namespace nudglet::desktop {

struct BatchLinkExtractorWorkspaceOptions {
    using FileSelectionResult = nudglet::OperationResult<std::vector<std::filesystem::path>>;
    using FilePicker = std::function<FileSelectionResult()>;
    using FileExtractor = std::function<nudglet::OperationResult<nudglet::diagnostics::BatchLinkReport>(
        std::span<const std::filesystem::path>, std::stop_token)>;
    using TextExtractor = std::function<nudglet::OperationResult<nudglet::diagnostics::BatchLinkReport>(
        std::span<const nudglet::diagnostics::BatchLinkTextSource>, std::stop_token)>;
    using ClipboardWriter = std::function<void(std::string_view)>;

    // Tests and embedding hosts can provide deterministic boundaries. The default workspace
    // uses the native multi-file picker, the shared bounded core operations, and FLTK clipboard.
    FilePicker choose_files;
    FileExtractor extract_files;
    TextExtractor extract_text;
    ClipboardWriter write_clipboard;
    std::size_t maximum_pasted_text_bytes{nudglet::diagnostics::kBatchLinkMaximumSourceBytes};
};

class BatchLinkExtractorWorkspace final {
public:
    explicit BatchLinkExtractorWorkspace(Fl_Tabs& parent_tabs,
                                         BatchLinkExtractorWorkspaceOptions options = {});
    ~BatchLinkExtractorWorkspace();

    BatchLinkExtractorWorkspace(const BatchLinkExtractorWorkspace&) = delete;
    BatchLinkExtractorWorkspace& operator=(const BatchLinkExtractorWorkspace&) = delete;
    BatchLinkExtractorWorkspace(BatchLinkExtractorWorkspace&&) = delete;
    BatchLinkExtractorWorkspace& operator=(BatchLinkExtractorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
