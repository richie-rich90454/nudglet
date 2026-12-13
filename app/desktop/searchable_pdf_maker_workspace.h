// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds the local, review-first searchable-PDF workflow to the dashboard.
class SearchablePdfMakerWorkspace final {
public:
    explicit SearchablePdfMakerWorkspace(Fl_Tabs& parent_tabs);
    ~SearchablePdfMakerWorkspace();

    SearchablePdfMakerWorkspace(const SearchablePdfMakerWorkspace&) = delete;
    SearchablePdfMakerWorkspace& operator=(const SearchablePdfMakerWorkspace&) = delete;
    SearchablePdfMakerWorkspace(SearchablePdfMakerWorkspace&&) = delete;
    SearchablePdfMakerWorkspace& operator=(SearchablePdfMakerWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
