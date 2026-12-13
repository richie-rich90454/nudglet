// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/document_photo_rectifier.h"
#include "nudglet/diagnostics/ffmpeg_image_decoder.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <stop_token>

class Fl_Tabs;

namespace nudglet::desktop {

// Empty callbacks retain the native pickers and production image operations. Tests can provide
// deterministic selections and scripted processing results without opening native dialogs.
struct DocumentPhotoRectifierWorkspaceDependencies final {
    std::function<std::optional<std::filesystem::path>(std::string& error)> choose_image;
    std::function<std::optional<std::filesystem::path>(std::string& error)> choose_destination;
    std::function<OperationResult<diagnostics::DecodedRasterImage>(const std::filesystem::path& path,
        const diagnostics::RasterImageDecodeOptions& options, std::stop_token cancellation)> decode_image;
    std::function<OperationResult<diagnostics::DocumentPhotoCornerDetection>(
        const diagnostics::DocumentPhotoRasterView& image,
        const diagnostics::DocumentPhotoCornerDetectionOptions& options,
        std::stop_token cancellation)> detect_corners;
    std::function<OperationResult<diagnostics::DocumentPhotoRectifierResult>(
        const diagnostics::DocumentPhotoRasterView& image,
        const diagnostics::DocumentPhotoQuadrilateral& corners,
        const diagnostics::DocumentPhotoRectifierOptions& options,
        std::stop_token cancellation)> rectify;
};

// Adds a local, review-first document-photo rectification page to the dashboard.
class DocumentPhotoRectifierWorkspace final {
public:
    explicit DocumentPhotoRectifierWorkspace(
        Fl_Tabs& parent_tabs,
        DocumentPhotoRectifierWorkspaceDependencies dependencies = {});
    ~DocumentPhotoRectifierWorkspace();

    DocumentPhotoRectifierWorkspace(const DocumentPhotoRectifierWorkspace&) = delete;
    DocumentPhotoRectifierWorkspace& operator=(const DocumentPhotoRectifierWorkspace&) = delete;
    DocumentPhotoRectifierWorkspace(DocumentPhotoRectifierWorkspace&&) = delete;
    DocumentPhotoRectifierWorkspace& operator=(DocumentPhotoRectifierWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
