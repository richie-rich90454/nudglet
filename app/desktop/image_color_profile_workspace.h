// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/image_color_profile_doctor.h"
#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

class Fl_Tabs;

namespace nudglet::desktop {

struct EmbeddedIccExtractionSummary {
    std::optional<diagnostics::ImageEmbeddedIccContainer> container;
    std::size_t profile_bytes{};
    std::string profile_class;
    bool profile_exported{};
};

// Runs the same bounded, read-only extraction and exclusive verified publication used by the
// desktop page. Paths are supplied explicitly so the workflow can be exercised without dialogs.
[[nodiscard]] OperationResult<EmbeddedIccExtractionSummary>
extract_embedded_icc_profile_to_new_file(const std::filesystem::path& image_path,
                                         const std::filesystem::path& output_path,
                                         std::stop_token cancellation = {});

// Adds the local-only Image Color Profile Doctor page to the dashboard.
// Keep this object alive while the dashboard is shown and destroy it before parent_tabs.
class ImageColorProfileWorkspace final {
public:
    explicit ImageColorProfileWorkspace(Fl_Tabs& parent_tabs);
    ~ImageColorProfileWorkspace();

    ImageColorProfileWorkspace(const ImageColorProfileWorkspace&) = delete;
    ImageColorProfileWorkspace& operator=(const ImageColorProfileWorkspace&) = delete;
    ImageColorProfileWorkspace(ImageColorProfileWorkspace&&) = delete;
    ImageColorProfileWorkspace& operator=(ImageColorProfileWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
