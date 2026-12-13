// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a local CSV locale/type review page with a source-preserving candidate export.
class CsvLocaleNormalizerWorkspace final {
public:
    explicit CsvLocaleNormalizerWorkspace(Fl_Tabs& parent_tabs);
    ~CsvLocaleNormalizerWorkspace();

    CsvLocaleNormalizerWorkspace(const CsvLocaleNormalizerWorkspace&) = delete;
    CsvLocaleNormalizerWorkspace& operator=(const CsvLocaleNormalizerWorkspace&) = delete;
    CsvLocaleNormalizerWorkspace(CsvLocaleNormalizerWorkspace&&) = delete;
    CsvLocaleNormalizerWorkspace& operator=(CsvLocaleNormalizerWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
