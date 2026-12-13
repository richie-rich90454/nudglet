// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a local-only image print-size preflight page to the dashboard.
class ImagePrintSizeWorkspace final {
public:
    explicit ImagePrintSizeWorkspace(Fl_Tabs& parent_tabs);
    ~ImagePrintSizeWorkspace();

    ImagePrintSizeWorkspace(const ImagePrintSizeWorkspace&) = delete;
    ImagePrintSizeWorkspace& operator=(const ImagePrintSizeWorkspace&) = delete;
    ImagePrintSizeWorkspace(ImagePrintSizeWorkspace&&) = delete;
    ImagePrintSizeWorkspace& operator=(ImagePrintSizeWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
