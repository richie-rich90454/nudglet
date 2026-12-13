// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;
class Fl_Window;

namespace nudglet::desktop {

enum class DesktopAppearance {
    standard,
    high_contrast,
};

// Persisted application-wide appearance preference. Loading and applying this object does not
// create any processing engines or access user documents.
class DesktopPreferences final {
  public:
    [[nodiscard]] static DesktopPreferences load();

    [[nodiscard]] DesktopAppearance appearance() const noexcept { return appearance_; }
    void set_appearance(DesktopAppearance appearance) noexcept;
    void apply() const noexcept;

  private:
    explicit DesktopPreferences(DesktopAppearance appearance) noexcept : appearance_(appearance) {}

    DesktopAppearance appearance_{DesktopAppearance::standard};
};

class DesktopSettingsWorkspace final {
  public:
    DesktopSettingsWorkspace(Fl_Tabs& parent_tabs, DesktopPreferences& preferences, Fl_Window& window);
    ~DesktopSettingsWorkspace();

    DesktopSettingsWorkspace(const DesktopSettingsWorkspace&) = delete;
    DesktopSettingsWorkspace& operator=(const DesktopSettingsWorkspace&) = delete;
    DesktopSettingsWorkspace(DesktopSettingsWorkspace&&) = delete;
    DesktopSettingsWorkspace& operator=(DesktopSettingsWorkspace&&) = delete;

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
