// SPDX-License-Identifier: GPL-3.0-only
#include "desktop_settings_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Preferences.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Window.H>

#include <algorithm>
#include <memory>

namespace nudglet::desktop {
namespace {

constexpr int kStandardAppearance = 0;
constexpr int kHighContrastAppearance = 1;

[[nodiscard]] int appearance_index(DesktopAppearance appearance) noexcept {
    return appearance == DesktopAppearance::high_contrast ? kHighContrastAppearance : kStandardAppearance;
}

[[nodiscard]] DesktopAppearance appearance_from_index(int index) noexcept {
    return index == kHighContrastAppearance ? DesktopAppearance::high_contrast
                                             : DesktopAppearance::standard;
}

} // namespace

DesktopPreferences DesktopPreferences::load() {
    Fl_Preferences preferences(Fl_Preferences::USER, "Nudglet", "DesktopSettings");
    int stored_appearance = kStandardAppearance;
    preferences.get("appearance", stored_appearance, kStandardAppearance);
    return DesktopPreferences(appearance_from_index(stored_appearance));
}

void DesktopPreferences::set_appearance(DesktopAppearance appearance) noexcept {
    appearance_ = appearance == DesktopAppearance::high_contrast
                      ? DesktopAppearance::high_contrast
                      : DesktopAppearance::standard;
    Fl_Preferences preferences(Fl_Preferences::USER, "Nudglet", "DesktopSettings");
    preferences.set("appearance", appearance_index(appearance_));
    preferences.flush();
}

void DesktopPreferences::apply() const noexcept {
    Fl::scheme("gtk+");
    if (appearance_ == DesktopAppearance::high_contrast) {
        Fl::background(0U, 0U, 0U);
        Fl::background2(18U, 18U, 18U);
        Fl::foreground(255U, 255U, 255U);
    } else {
        Fl::background(247U, 246U, 242U);
        Fl::background2(255U, 255U, 255U);
        Fl::foreground(39U, 43U, 46U);
    }
    Fl::redraw();
}

class DesktopSettingsWorkspace::Impl final {
  public:
    Impl(Fl_Tabs& parent_tabs, DesktopPreferences& preferences, Fl_Window& window)
        : parent_tabs_(&parent_tabs), preferences_(&preferences), window_(&window) {
        build_page();
    }

  private:
    static void appearance_changed(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->appearance_choice_ == nullptr) return;
        const auto appearance = appearance_from_index(self->appearance_choice_->value());
        (void)self->preferences_->set_appearance(appearance);
        self->preferences_->apply();
        self->window_->redraw();
        self->status_->copy_label(
            appearance == DesktopAppearance::high_contrast
                ? "High contrast appearance applied and saved for this user."
                : "Standard appearance applied and saved for this user.");
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 24;
        const int full = std::max(120, width - 48);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Settings");
        page_->begin();

        auto* title = new Fl_Box(left, y + 34, full, 34, "Application settings");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(22);

        auto* intro = new Fl_Box(left, y + 78, full, 52,
            "Choose an appearance for Nudglet. This setting is stored in your user preferences; "
            "your recent file paths and document contents are not stored here.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(14);

        auto* appearance_label = new Fl_Box(left, y + 154, 240, 28, "Application appearance");
        appearance_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        appearance_label->labelfont(FL_BOLD);
        appearance_label->labelsize(14);

        appearance_choice_ = new Fl_Choice(left, y + 188, 280, 34);
        appearance_choice_->add("Standard");
        appearance_choice_->add("High contrast");
        appearance_choice_->value(appearance_index(preferences_->appearance()));
        appearance_choice_->callback(appearance_changed, this);

        auto* note = new Fl_Box(left, y + 238, full, 64,
            "High contrast changes the global FLTK background and foreground palette. "
            "Some tool previews use their own colors to preserve accurate visual evidence.");
        note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        note->labelsize(13);

        status_ = new Fl_Box(left, y + 328, full, 30, "Appearance preference loaded.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        status_->labelsize(13);

        page_->end();
        parent_tabs_->end();
    }

    Fl_Tabs* parent_tabs_{};
    DesktopPreferences* preferences_{};
    Fl_Window* window_{};
    Fl_Group* page_{};
    Fl_Choice* appearance_choice_{};
    Fl_Box* status_{};
};

DesktopSettingsWorkspace::DesktopSettingsWorkspace(Fl_Tabs& parent_tabs,
                                                   DesktopPreferences& preferences,
                                                   Fl_Window& window)
    : impl_(std::make_unique<Impl>(parent_tabs, preferences, window)) {}

DesktopSettingsWorkspace::~DesktopSettingsWorkspace() = default;

} // namespace nudglet::desktop
