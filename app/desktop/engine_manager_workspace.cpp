// SPDX-License-Identifier: GPL-3.0-only
#include "engine_manager_workspace.h"

#include "nudglet/engines/engine_catalog.h"
#include "nudglet/engines/engine_manager.h"
#include "nudglet/engines/engine_signature_trust_store.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/fl_ask.H>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

namespace engines = nudglet::engines;
constexpr double kUiPollSeconds = 0.1;
constexpr std::size_t kMaximumPathBytes = 32U << 10U;
constexpr std::size_t kMaximumCatalogDisplayBytes = 1U << 20U;

enum class Action { choose_catalog, trust_catalog, refresh, choose_package, choose_signature,
                    choose_public_key, trust_public_key, forget_public_key,
                    plan_install, install, plan_remove, remove, activate, unload, selection_changed };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    Action action{};
    bool success{};
    std::string message;
    std::optional<std::vector<engines::EngineInventoryEntry>> inventory;
    std::optional<engines::EngineInstallPlan> install_plan;
    std::optional<engines::EngineRemovePlan> remove_plan;
    std::optional<engines::EngineActivation> activation;
};

[[nodiscard]] std::string path_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    std::string result;
    result.reserve(encoded.size());
    for (const auto byte : encoded) result.push_back(static_cast<char>(byte));
    return result;
}

[[nodiscard]] std::optional<std::filesystem::path> absolute_path(std::string_view value,
                                                                  std::string& error) {
    if (value.empty() || value.size() > kMaximumPathBytes || value.find('\0') != std::string_view::npos) {
        error = "The selected local path is empty or exceeds the path limit.";
        return std::nullopt;
    }
    std::error_code filesystem_error;
    const auto path = std::filesystem::absolute(std::filesystem::u8path(value), filesystem_error);
    if (filesystem_error || path.empty() || !path.is_absolute() || path != path.lexically_normal()) {
        error = "The selected local path could not be resolved safely.";
        return std::nullopt;
    }
    return path;
}

[[nodiscard]] std::string safe_text(std::string_view input, std::size_t limit = 2'000U) {
    std::string result;
    result.reserve(std::min(input.size(), limit));
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 17U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xEF\xBB\xBF", "\\uFEFF"}, {"\xE2\x81\xA0", "\\u2060"},
        {"\xE2\x80\x8A", "\\u200A"},
    }};
    std::size_t offset = 0U;
    for (; offset < input.size() && result.size() < limit;) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                result.append(replacement);
                offset += sequence.size();
                escaped = true;
                break;
            }
        }
        if (escaped) continue;
        const auto first = static_cast<unsigned char>(input[offset]);
        if (first < 0x20U || first == 0x7FU) {
            result.push_back(' ');
            ++offset;
            continue;
        }
        if (first == '@') {
            result.append("\\x40");
            ++offset;
            continue;
        }
        const std::size_t count = first < 0x80U ? 1U : (first & 0xE0U) == 0xC0U ? 2U :
                                  (first & 0xF0U) == 0xE0U ? 3U : (first & 0xF8U) == 0xF0U ? 4U : 1U;
        if (count > input.size() - offset) {
            result.push_back('?');
            ++offset;
            continue;
        }
        const auto bytes = input.substr(offset, count);
        if (count == 2U && first == 0xC2U && static_cast<unsigned char>(input[offset + 1U]) >= 0x80U &&
            static_cast<unsigned char>(input[offset + 1U]) <= 0x9FU) {
            result.push_back(' ');
        } else {
            result.append(bytes);
        }
        offset += count;
    }
    if (offset < input.size() && result.size() + 3U <= limit) result.append("…");
    return result;
}

[[nodiscard]] std::string safe_choice_text(std::string_view input) {
    auto result = safe_text(input, 4'000U);
    std::string escaped;
    escaped.reserve(result.size());
    for (const auto byte : result) {
        if (byte == '%') escaped.push_back('%');
        escaped.push_back(byte);
    }
    return escaped;
}

[[nodiscard]] std::string availability_label(engines::EngineAvailability value) {
    return std::string(engines::to_string(value));
}

[[nodiscard]] std::string inventory_line(const engines::EngineInventoryEntry& item) {
    std::string line = safe_text(item.metadata.display_name, 88U) + "  ·  " +
                       safe_text(item.metadata.version.value_or("version not listed"), 32U) + "  ·  " +
                       availability_label(item.availability);
    return line;
}

[[nodiscard]] std::string metadata_details(const engines::EngineInventoryEntry& entry) {
    const auto& metadata = entry.metadata;
    std::string text;
    text.reserve(4'096U);
    text += "Name: " + safe_text(metadata.display_name) + "\n";
    text += "Kind: " + std::string(engines::to_string(metadata.kind)) + "\n";
    text += "Version: " + safe_text(metadata.version.value_or("not provided")) + "\n";
    text += "Availability: " + availability_label(entry.availability) + "\n";
    text += "Details: " + safe_text(entry.availability_explanation) + "\n";
    text += "Package size: ";
    text += metadata.package_size_bytes ? std::to_string(*metadata.package_size_bytes) + " bytes\n" : "not listed\n";
    text += "Installed size: ";
    text += metadata.installed_size_bytes ? std::to_string(*metadata.installed_size_bytes) + " bytes\n" : "not listed\n";
    text += "Capabilities: ";
    if (!metadata.capabilities) {
        text += "unknown\n";
    } else if (metadata.capabilities->empty()) {
        text += "none listed\n";
    } else {
        text += "\n";
        for (const auto& capability : *metadata.capabilities) text += "  • " + safe_text(capability, 256U) + "\n";
    }
    if (metadata.license) {
        text += "\nLicense: " + safe_text(metadata.license->display_name) + " (" +
                safe_text(metadata.license->identifier) + ")\n";
        if (metadata.license->full_text) {
            text += "\n" + safe_text(*metadata.license->full_text, kMaximumCatalogDisplayBytes) + "\n";
        } else if (metadata.license->information_url) {
            text += "License information URL: " + safe_text(*metadata.license->information_url) +
                    " (not opened automatically)\n";
        } else {
            text += "License text was not supplied. Review the license separately before installation.\n";
        }
    } else {
        text += "\nLicense metadata is missing. This release cannot be planned for installation.\n";
    }
    text += "\nSignature: ";
    if (!metadata.signature) {
        text += "no signature metadata supplied\n";
    } else {
        text += safe_text(metadata.signature->format) + "; signer " +
                safe_text(metadata.signature->expected_signer) + "\n";
        text += "Key ID: " + safe_text(metadata.signature->expected_key_id.value_or("not provided")) + "\n";
        text += "Verification uses an Ed25519 key you explicitly trust for this exact signer and key ID. The trust lasts only for this application session.\n";
    }
    if (entry.installed_path) text += "\nInstalled locally: yes\n";
    return text;
}

[[nodiscard]] std::string error_message(const engines::EngineManagerError& error) {
    return safe_text(error.message, 4'000U);
}

[[nodiscard]] std::optional<std::string> read_local_catalog(const std::filesystem::path& path,
                                                            std::string& error) {
    if (!path.is_absolute()) {
        error = "Choose a local catalog file with an absolute path.";
        return std::nullopt;
    }
#if defined(_WIN32)
    const auto handle = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT |
                                          FILE_FLAG_SEQUENTIAL_SCAN,
                                      nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        error = "The selected catalog could not be opened for local reading.";
        return std::nullopt;
    }
    BY_HANDLE_FILE_INFORMATION before{};
    if (!::GetFileInformationByHandle(handle, &before) ||
        (before.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0U) {
        ::CloseHandle(handle);
        error = "The catalog must be an ordinary file, not a directory or reparse point.";
        return std::nullopt;
    }
    const auto size = (static_cast<std::uint64_t>(before.nFileSizeHigh) << 32U) | before.nFileSizeLow;
    if (size == 0U || size > engines::kEngineCatalogMaximumBytes) {
        ::CloseHandle(handle);
        error = "The catalog is empty or exceeds the configured 16 MiB limit.";
        return std::nullopt;
    }
    std::string bytes(static_cast<std::size_t>(size), '\0');
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        DWORD count = 0U;
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        if (!::ReadFile(handle, bytes.data() + offset, amount, &count, nullptr) || count == 0U) {
            ::CloseHandle(handle);
            error = "The catalog changed or ended while it was read.";
            return std::nullopt;
        }
        offset += count;
    }
    char extra{};
    DWORD count = 0U;
    BY_HANDLE_FILE_INFORMATION after{};
    const bool stable = ::ReadFile(handle, &extra, 1U, &count, nullptr) && count == 0U &&
                        ::GetFileInformationByHandle(handle, &after) && before.nFileSizeHigh == after.nFileSizeHigh &&
                        before.nFileSizeLow == after.nFileSizeLow &&
                        before.ftLastWriteTime.dwHighDateTime == after.ftLastWriteTime.dwHighDateTime &&
                        before.ftLastWriteTime.dwLowDateTime == after.ftLastWriteTime.dwLowDateTime;
    ::CloseHandle(handle);
    if (!stable) {
        error = "The catalog changed while it was read.";
        return std::nullopt;
    }
    return bytes;
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (descriptor < 0) {
        error = "The selected catalog could not be opened as a non-symlink local file.";
        return std::nullopt;
    }
    struct stat before{};
    if (::fstat(descriptor, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size <= 0 ||
        static_cast<std::uintmax_t>(before.st_size) > engines::kEngineCatalogMaximumBytes) {
        ::close(descriptor);
        error = "The catalog must be an ordinary file within the 16 MiB input limit.";
        return std::nullopt;
    }
    std::string bytes(static_cast<std::size_t>(before.st_size), '\0');
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = ::read(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ::close(descriptor);
            error = "The catalog changed or ended while it was read.";
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(count);
    }
    char extra{};
    ssize_t extra_count{};
    do {
        extra_count = ::read(descriptor, &extra, 1U);
    } while (extra_count < 0 && errno == EINTR);
    struct stat after{};
    bool stable = extra_count == 0 && ::fstat(descriptor, &after) == 0 && before.st_dev == after.st_dev &&
                  before.st_ino == after.st_ino && before.st_size == after.st_size &&
                  before.st_mtime == after.st_mtime && before.st_ctime == after.st_ctime;
#if defined(__APPLE__)
    stable = stable && before.st_mtimespec.tv_nsec == after.st_mtimespec.tv_nsec &&
             before.st_ctimespec.tv_nsec == after.st_ctimespec.tv_nsec;
#else
    stable = stable && before.st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
             before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
#endif
    ::close(descriptor);
    if (!stable) {
        error = "The catalog changed while it was read.";
        return std::nullopt;
    }
    return bytes;
#endif
}

} // namespace

class EngineManagerWorkspace::Impl final {
  public:
    Impl(Fl_Tabs& parent, engines::EngineManager& manager,
         std::shared_ptr<engines::EngineSignatureTrustStore> signature_trust, std::string storage_status)
        : parent_(&parent), manager_(&manager), signature_trust_(std::move(signature_trust)),
          storage_status_(std::move(storage_status)) {
        build_ui();
        if (!storage_status_.empty()) {
            status_->copy_label(("Status: engine storage is unavailable: " + safe_text(storage_status_, 240U)).c_str());
        }
        Fl::add_timeout(kUiPollSeconds, poll_callback, this);
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        for (auto* context : contexts_) delete context;
        if (page_ != nullptr && parent_ != nullptr) {
            parent_->remove(page_);
            delete page_;
        }
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->perform(context->action);
    }

    static void selection_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_details();
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        std::optional<Completion> completed;
        {
            std::lock_guard lock(self->completion_mutex_);
            if (self->completion_) {
                completed = std::move(self->completion_);
                self->completion_.reset();
            }
        }
        if (completed) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->set_enabled(true);
            const auto status_text = "Status: " + completed->message;
            self->status_->copy_label(status_text.c_str());
            if (completed->inventory) self->replace_inventory(std::move(*completed->inventory));
            if (completed->install_plan) {
                self->pending_install_plan_ = std::move(completed->install_plan);
                self->describe_install_plan(*self->pending_install_plan_);
            }
            if (completed->remove_plan) {
                self->pending_remove_plan_ = std::move(completed->remove_plan);
                self->describe_remove_plan(*self->pending_remove_plan_);
            }
            if (completed->activation) {
                auto activation = std::move(*completed->activation);
                const auto name = activation.engine_id;
                self->activations_[name] = std::move(activation);
                self->status_->copy_label(("Status: read-only package lease opened for " + safe_text(name) +
                                           "; the workspace holds it until unloaded.").c_str());
            }
        }
        Fl::repeat_timeout(kUiPollSeconds, poll_callback, self);
    }

  private:
    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 14;
        const int full = std::max(120, width - 28);
        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Engine Manager");
        page_->begin();
        auto* title = new Fl_Box(left, y + 10, full, 26, "Local Engine Manager");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 38, full, 48,
            "Import a local catalog only after reviewing and explicitly trusting its source. Packages are selected from local files; this manager does not download, run vendor installers, or execute package code. Explicit activation opens a read-only directory lease for a local consumer.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        catalog_path_ = new Fl_Input(left, y + 94, std::max(120, full - 134), 28, "Catalog file");
        catalog_path_->align(FL_ALIGN_LEFT);
        catalog_path_->maximum_size(static_cast<int>(kMaximumPathBytes));
        add_button(left + full - 124, y + 94, 124, "Choose catalog…", Action::choose_catalog);
        add_button(left, y + 128, 170, "Trust and import catalog", Action::trust_catalog, true);
        refresh_button_ = add_button(left + 180, y + 128, 112, "Refresh inventory", Action::refresh);
        status_ = new Fl_Box(left + 304, y + 128, std::max(100, full - 304), 32,
                             "Status: no catalog has been trusted for this session.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        auto* engine_label = new Fl_Box(left, y + 168, full, 22,
                                        "Engine inventory — metadata is from the explicitly trusted local catalog");
        engine_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        engine_label->labelfont(FL_BOLD);
        inventory_ = new Fl_Browser(left, y + 192, full, std::max(80, height - 506));
        inventory_->type(FL_HOLD_BROWSER);
        inventory_->textsize(11);
        inventory_->callback(selection_callback, this);
        details_ = new Fl_Multiline_Output(left, y + height - 300, full, 72, "Selected engine and license details");
        details_->align(FL_ALIGN_TOP_LEFT);
        auto* package_label = new Fl_Box(left, y + height - 218, full, 20,
                                         "Installation requires a local package and any exact license acceptance");
        package_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        package_label->labelfont(FL_BOLD);
        package_path_ = new Fl_Input(left, y + height - 194, std::max(120, full - 134), 26, "Package");
        package_path_->align(FL_ALIGN_LEFT);
        package_path_->maximum_size(static_cast<int>(kMaximumPathBytes));
        add_button(left + full - 124, y + height - 194, 124, "Choose package…", Action::choose_package);
        public_key_path_ = new Fl_Input(left, y + height - 164, std::max(120, full - 134), 26, "Publisher key PEM");
        public_key_path_->align(FL_ALIGN_LEFT);
        public_key_path_->maximum_size(static_cast<int>(kMaximumPathBytes));
        add_button(left + full - 124, y + height - 164, 124, "Choose key…", Action::choose_public_key);
        signature_path_ = new Fl_Input(left, y + height - 134, std::max(120, full - 134), 26, "Detached signature");
        signature_path_->align(FL_ALIGN_LEFT);
        signature_path_->maximum_size(static_cast<int>(kMaximumPathBytes));
        add_button(left + full - 124, y + height - 134, 124, "Choose signature…", Action::choose_signature);
        trust_key_button_ = add_button(left, y + height - 102, 190, "Trust key for this session", Action::trust_public_key);
        forget_key_button_ = add_button(left + 200, y + height - 102, 190, "Forget session key", Action::forget_public_key);
        accept_license_ = new Fl_Check_Button(left, y + height - 72, full, 24,
            "I reviewed and accept the exact license identifier displayed above for this install.");
        accept_license_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        plan_install_button_ = add_button(left, y + height - 42, 145, "Plan installation", Action::plan_install, true);
        install_button_ = add_button(left + 154, y + height - 42, 150, "Confirm and install", Action::install, true);
        remove_button_ = add_button(left + 313, y + height - 42, 135, "Plan removal", Action::plan_remove);
        execute_remove_button_ = add_button(left + 457, y + height - 42, 142, "Confirm removal", Action::remove);
        activate_button_ = add_button(left + 608, y + height - 42, 118, "Activate", Action::activate);
        unload_button_ = add_button(left + 735, y + height - 42, std::max(100, full - 735), "Unload", Action::unload);
        page_->end();
        parent_->end();
        page_->resizable(inventory_);
        page_->init_sizes();
        set_enabled(true);
        install_button_->deactivate();
        execute_remove_button_->deactivate();
        activate_button_->deactivate();
        unload_button_->deactivate();
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 28, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto* context = new ActionContext{this, action};
        contexts_.push_back(context);
        button->callback(action_callback, context);
        return button;
    }

    void set_enabled(bool enabled) {
        const std::array<Fl_Widget*, 11U> controls{
            catalog_path_, package_path_, public_key_path_, signature_path_, accept_license_, refresh_button_,
            plan_install_button_, install_button_, remove_button_, execute_remove_button_, activate_button_};
        for (auto* control : controls) {
            if (control == nullptr) continue;
            if (enabled) control->activate(); else control->deactivate();
        }
        if (unload_button_ != nullptr) {
            if (enabled && !activations_.empty()) unload_button_->activate(); else unload_button_->deactivate();
        }
        if (trust_key_button_ != nullptr) {
            if (enabled) trust_key_button_->activate(); else trust_key_button_->deactivate();
        }
        if (forget_key_button_ != nullptr) {
            if (enabled) forget_key_button_->activate(); else forget_key_button_->deactivate();
        }
        if (inventory_ != nullptr) {
            if (enabled) inventory_->activate(); else inventory_->deactivate();
        }
        for (auto* context : contexts_) {
            if (context == nullptr) continue;
            // Buttons with independent prerequisites are narrowed again after the generic busy state.
        }
        if (enabled) update_action_states();
        busy_ = !enabled;
    }

    void update_action_states() {
        const auto selected = selected_index();
        if (selected == inventory_items_.size()) {
            plan_install_button_->deactivate();
            remove_button_->deactivate();
            activate_button_->deactivate();
            trust_key_button_->deactivate();
            forget_key_button_->deactivate();
        } else {
            const auto& entry = inventory_items_[selected];
            plan_install_button_->activate();
            if (entry.installed_path) {
                remove_button_->activate();
                activate_button_->activate();
            } else {
                remove_button_->deactivate();
                activate_button_->deactivate();
            }
            if (entry.metadata.signature && entry.metadata.signature->expected_key_id && signature_trust_) {
                trust_key_button_->activate();
                forget_key_button_->activate();
            } else {
                trust_key_button_->deactivate();
                forget_key_button_->deactivate();
            }
        }
        install_button_->deactivate();
        execute_remove_button_->deactivate();
        if (pending_install_plan_) install_button_->activate();
        if (pending_remove_plan_) execute_remove_button_->activate();
        if (!activations_.empty()) unload_button_->activate();
        else unload_button_->deactivate();
    }

    [[nodiscard]] std::size_t selected_index() const {
        const int selected = inventory_ == nullptr ? 0 : inventory_->value();
        if (selected <= 0) return inventory_items_.size();
        const auto index = static_cast<std::size_t>(selected - 1);
        return index < inventory_items_.size() ? index : inventory_items_.size();
    }

    void show_selected_details() {
        pending_install_plan_.reset();
        pending_remove_plan_.reset();
        install_button_->deactivate();
        execute_remove_button_->deactivate();
        const auto index = selected_index();
        if (index >= inventory_items_.size()) {
            details_->value("Select an engine to review its version, availability, signature metadata, and license.");
            update_action_states();
            return;
        }
        const auto text = metadata_details(inventory_items_[index]);
        details_->value(text.c_str());
        accept_license_->value(0);
        update_action_states();
    }

    void replace_inventory(std::vector<engines::EngineInventoryEntry> inventory) {
        inventory_items_ = std::move(inventory);
        inventory_->clear();
        for (const auto& entry : inventory_items_) {
            const auto line = inventory_line(entry);
            inventory_->add(line.c_str());
        }
        pending_install_plan_.reset();
        pending_remove_plan_.reset();
        install_button_->deactivate();
        execute_remove_button_->deactivate();
        if (!inventory_items_.empty()) inventory_->select(1);
        show_selected_details();
    }

    void describe_install_plan(const engines::EngineInstallPlan& plan) {
        std::string text = "Installation plan prepared for " + safe_text(plan.engine_id) + " " +
                           safe_text(plan.version) + ".\n";
        text += "Package bytes: " + std::to_string(plan.artifact_size_bytes) +
                "; required free space: " + std::to_string(plan.required_free_space_bytes) + ".\n";
        text += "SHA-256: " + safe_text(plan.checksum.hexadecimal_digest) + "\n";
        text += "Signature state: " + std::string(engines::to_string(plan.signature_state)) + ".\n";
        if (plan.verified_signer) text += "Verified signer: " + safe_text(*plan.verified_signer) + "\n";
        else if (plan.signature_state == engines::EngineSignatureState::verification_unavailable)
            text += "No verifier/trust root is configured; installation is blocked unless manager policy allows this unsigned artifact.\n";
        if (plan.license_to_display)
            text += "Accepted license: " + safe_text(plan.license_to_display->identifier) + "\n";
        details_->value(text.c_str());
        install_button_->activate();
        status_->copy_label("Status: review the exact plan and then explicitly confirm installation.");
    }

    void describe_remove_plan(const engines::EngineRemovePlan& plan) {
        const auto text = "Removal plan for " + safe_text(plan.engine_id) + " " +
                          safe_text(plan.installed_version) + ".\nManaged path: " + safe_text(path_utf8(plan.install_path)) +
                          "\nSpace to reclaim: " + std::to_string(plan.reclaimable_bytes) + " bytes.\n" +
                          "Existing external files are not targeted by this managed removal.";
        details_->value(text.c_str());
        execute_remove_button_->activate();
        status_->copy_label("Status: review the removal target and then explicitly confirm removal.");
    }

    template <typename Work>
    void start_work(Action action, Work work) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        busy_ = true;
        set_enabled(false);
        status_->copy_label("Status: working with the selected local metadata or package…");
        worker_ = std::jthread([this, action, work = std::move(work)](std::stop_token stop) mutable {
            Completion completed;
            completed.action = action;
            if (stop.stop_requested()) {
                completed.message = "Operation cancelled before it started.";
            } else {
                try {
                    completed = work();
                    completed.action = action;
                } catch (const std::exception& exception) {
                    completed.success = false;
                    completed.message = "Operation failed: " + safe_text(exception.what(), 1'000U);
                } catch (...) {
                    completed.success = false;
                    completed.message = "Operation failed with an unexpected internal error.";
                }
            }
            std::lock_guard lock(completion_mutex_);
            completion_ = std::move(completed);
        });
    }

    void perform(Action action) {
        if (busy_) return;
        switch (action) {
        case Action::choose_catalog:
            choose_file(*catalog_path_, "Choose a local engine catalog", "JSON catalog\t*.json\nAll files\t*");
            break;
        case Action::trust_catalog:
            trust_catalog();
            break;
        case Action::refresh:
            start_work(action, [manager = manager_]() {
                Completion result;
                auto inventory = manager->list_engines();
                if (const auto* error = std::get_if<engines::EngineManagerError>(&inventory)) {
                    result.message = error_message(*error);
                    return result;
                }
                result.success = true;
                result.message = "Inventory refreshed. No engine was activated.";
                result.inventory = std::get<std::vector<engines::EngineInventoryEntry>>(std::move(inventory));
                return result;
            });
            break;
        case Action::choose_package:
            choose_file(*package_path_, "Choose a local engine package", "Packages\t*.{zip,tar,tar.gz,tgz}\nAll files\t*");
            break;
        case Action::choose_signature:
            choose_file(*signature_path_, "Choose a local detached signature", "Signature files\t*.{sig,asc,signature}\nAll files\t*");
            break;
        case Action::choose_public_key:
            choose_file(*public_key_path_, "Choose a local Ed25519 public key", "PEM public keys\t*.{pem,pub}\nAll files\t*");
            break;
        case Action::trust_public_key:
            trust_public_key();
            break;
        case Action::forget_public_key:
            forget_public_key();
            break;
        case Action::plan_install:
            plan_install();
            break;
        case Action::install:
            execute_install();
            break;
        case Action::plan_remove:
            plan_remove();
            break;
        case Action::remove:
            execute_remove();
            break;
        case Action::activate:
            activate_selected();
            break;
        case Action::unload:
            if (fl_choice("Release every engine lease held by this workspace? Active consumers must release their own leases separately.",
                           "Keep loaded", "Unload", nullptr) == 1) {
                activations_.clear();
                update_action_states();
                status_->copy_label("Status: workspace engine leases released.");
            }
            break;
        case Action::selection_changed:
            show_selected_details();
            break;
        }
    }

    void choose_file(Fl_Input& input, const char* title, const char* filter) {
        Fl_Native_File_Chooser chooser;
        chooser.title(title);
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.filter(filter);
        if (chooser.show() == 0 && chooser.filename() != nullptr) {
            const std::string_view selected(chooser.filename());
            if (selected.size() > kMaximumPathBytes) {
                status_->copy_label("Status: the selected path exceeds the configured path limit.");
                return;
            }
            input.value(chooser.filename());
            pending_install_plan_.reset();
            install_button_->deactivate();
        }
    }

    void trust_catalog() {
        const char* path_value = catalog_path_->value();
        if (path_value == nullptr || path_value[0] == '\0') {
            status_->copy_label("Status: choose a local catalog file first.");
            return;
        }
        if (fl_choice("Trust this local catalog source for engine names, versions, dependencies, checksums, signer claims, and licenses? Only continue if you obtained it from a source you trust. No network request will be made.",
                       "Cancel", "Trust source", nullptr) != 1) return;
        std::string path_error;
        const auto selected_path = absolute_path(path_value, path_error);
        if (!selected_path) {
            status_->copy_label(("Status: " + safe_text(path_error, 300U)).c_str());
            return;
        }
        pending_install_plan_.reset();
        pending_remove_plan_.reset();
        install_button_->deactivate();
        execute_remove_button_->deactivate();
        start_work(Action::trust_catalog, [manager = manager_, path = *selected_path]() {
            Completion result;
            std::string read_error;
            const auto bytes = read_local_catalog(path, read_error);
            if (!bytes) {
                result.message = "Catalog was not imported: " + safe_text(read_error, 1'000U);
                return result;
            }
            const auto parsed = engines::decode_engine_catalog_json(*bytes);
            if (const auto* error = std::get_if<engines::EngineManagerError>(&parsed)) {
                result.message = "Catalog was not imported: " + error_message(*error);
                return result;
            }
            auto records = std::get<std::vector<engines::EngineMetadata>>(parsed);
            auto imported = manager->replace_catalog(std::move(records));
            if (const auto* error = std::get_if<engines::EngineManagerError>(&imported)) {
                result.message = "Catalog was not imported: " + error_message(*error);
                return result;
            }
            result.success = true;
            const auto basename = safe_text(path_utf8(path.filename()), 120U);
            result.message = "Explicitly trusted local catalog “" + basename + "” imported.";
            auto inventory = manager->list_engines();
            if (const auto* error = std::get_if<engines::EngineManagerError>(&inventory)) {
                result.message += " Inventory refresh failed: " + error_message(*error);
                return result;
            }
            result.inventory = std::get<std::vector<engines::EngineInventoryEntry>>(std::move(inventory));
            return result;
        });
    }

    void trust_public_key() {
        const auto index = selected_index();
        if (index >= inventory_items_.size() || !signature_trust_) return;
        const auto& metadata = inventory_items_[index].metadata;
        if (!metadata.signature || !metadata.signature->expected_key_id ||
            metadata.signature->expected_signer.empty()) {
            status_->copy_label("Status: the selected catalog entry does not provide an exact signer and key ID.");
            return;
        }
        if (metadata.signature->format != "ed25519-detached-raw-v1") {
            status_->copy_label("Status: this entry uses an unsupported signature format; no key trust was changed.");
            return;
        }
        if (public_key_path_->value() == nullptr || public_key_path_->value()[0] == '\0') {
            status_->copy_label("Status: choose a local Ed25519 public-key PEM first.");
            return;
        }
        std::string path_error;
        const auto key_path = absolute_path(public_key_path_->value(), path_error);
        if (!key_path) {
            status_->copy_label(("Status: " + safe_text(path_error, 300U)).c_str());
            return;
        }
        auto candidate_result = signature_trust_->inspect_ed25519_public_key_pem(*key_path);
        if (const auto* error = std::get_if<engines::EngineManagerError>(&candidate_result)) {
            status_->copy_label(("Status: public key was not trusted: " + error_message(*error)).c_str());
            return;
        }
        auto candidate = std::get<engines::EngineTrustedPublicKeyCandidate>(std::move(candidate_result));
        std::string confirmation = "Trust the public key with fingerprint " +
            safe_choice_text(candidate.fingerprint_sha256()) + " for this exact catalog identity?\n\nSigner: " +
            safe_choice_text(metadata.signature->expected_signer) + "\nKey ID: " +
            safe_choice_text(*metadata.signature->expected_key_id) +
            "\n\nConfirm the fingerprint with the publisher before trusting it. This choice is held only in memory until Nudglet exits.";
        if (fl_choice(confirmation.c_str(), "Cancel", "Trust key for session", nullptr) != 1) return;
        auto result = signature_trust_->trust_key_for_session(
            candidate, metadata.signature->expected_signer, *metadata.signature->expected_key_id);
        if (const auto* error = std::get_if<engines::EngineManagerError>(&result)) {
            status_->copy_label(("Status: key trust was not changed: " + error_message(*error)).c_str());
            return;
        }
        status_->copy_label(("Status: Ed25519 key " + safe_text(candidate.fingerprint_sha256()) +
                             " is trusted for this signer and key ID until exit.").c_str());
    }

    void forget_public_key() {
        const auto index = selected_index();
        if (index >= inventory_items_.size() || !signature_trust_) return;
        const auto& metadata = inventory_items_[index].metadata;
        if (!metadata.signature || !metadata.signature->expected_key_id ||
            metadata.signature->expected_signer.empty()) {
            status_->copy_label("Status: the selected catalog entry does not provide an exact signer and key ID.");
            return;
        }
        const auto signer = safe_choice_text(metadata.signature->expected_signer);
        const auto key_id = safe_choice_text(*metadata.signature->expected_key_id);
        const auto prompt = "Forget the session key trust for this exact identity?\n\nSigner: " + signer +
                            "\nKey ID: " + key_id +
                            "\nA pending package installation will no longer pass signature verification.";
        if (fl_choice(prompt.c_str(), "Keep trusted", "Forget key", nullptr) != 1) return;
        auto result = signature_trust_->forget_key_for_session(
            metadata.signature->expected_signer, *metadata.signature->expected_key_id);
        if (const auto* error = std::get_if<engines::EngineManagerError>(&result)) {
            status_->copy_label(("Status: key trust could not be revoked: " + error_message(*error)).c_str());
            return;
        }
        const bool was_forgotten = std::get<bool>(result);
        if (was_forgotten) {
            pending_install_plan_.reset();
            install_button_->deactivate();
        }
        status_->copy_label(was_forgotten
            ? "Status: session trust for the selected signer and key ID was forgotten."
            : "Status: no key was trusted for the selected signer and key ID.");
    }

    void plan_install() {
        const auto index = selected_index();
        if (index >= inventory_items_.size()) return;
        const auto& entry = inventory_items_[index];
        if (package_path_->value() == nullptr || package_path_->value()[0] == '\0') {
            status_->copy_label("Status: choose a local package file before planning an installation.");
            return;
        }
        if (entry.metadata.license && accept_license_->value() == 0) {
            status_->copy_label("Status: review and accept the exact license identifier before planning.");
            return;
        }
        std::string path_error;
        const auto package = absolute_path(package_path_->value(), path_error);
        if (!package) {
            status_->copy_label(("Status: " + safe_text(path_error, 300U)).c_str());
            return;
        }
        engines::EngineInstallRequest request;
        request.engine_id = entry.metadata.id;
        request.local_artifact = *package;
        if (signature_path_->value() != nullptr && signature_path_->value()[0] != '\0') {
            const auto signature = absolute_path(signature_path_->value(), path_error);
            if (!signature) {
                status_->copy_label(("Status: " + safe_text(path_error, 300U)).c_str());
                return;
            }
            request.local_detached_signature = *signature;
        }
        if (entry.metadata.license) request.accepted_license_identifier = entry.metadata.license->identifier;
        pending_install_plan_.reset();
        install_button_->deactivate();
        start_work(Action::plan_install, [manager = manager_, request = std::move(request)]() mutable {
            Completion result;
            auto plan = manager->plan_install(request);
            if (const auto* error = std::get_if<engines::EngineManagerError>(&plan)) {
                result.message = error_message(*error);
                return result;
            }
            result.success = true;
            result.message = "Installation plan is ready for explicit review.";
            result.install_plan = std::get<engines::EngineInstallPlan>(std::move(plan));
            return result;
        });
    }

    void execute_install() {
        if (!pending_install_plan_) return;
        const auto& plan = *pending_install_plan_;
        std::string confirmation = "Install " + safe_choice_text(plan.engine_id) + " " +
                                   safe_choice_text(plan.version) + " from the selected local package?\n\n";
        confirmation += "Bytes: " + std::to_string(plan.artifact_size_bytes) +
                        "\nRequired free space: " + std::to_string(plan.required_free_space_bytes) +
                        "\nSHA-256: " + safe_choice_text(plan.checksum.hexadecimal_digest) +
                        "\nSignature state: " + std::string(engines::to_string(plan.signature_state));
        if (plan.verified_signer) confirmation += "\nSigner: " + safe_choice_text(*plan.verified_signer);
        if (plan.signature_state == engines::EngineSignatureState::verification_unavailable)
            confirmation += "\nSignature could not be verified. Do not proceed unless your trust policy explicitly permits this.";
        if (fl_choice(confirmation.c_str(), "Cancel", "Install", nullptr) != 1) return;
        const auto accepted = *pending_install_plan_;
        pending_install_plan_.reset();
        start_work(Action::install, [manager = manager_, accepted]() {
            Completion result;
            auto installed = manager->execute_install(accepted);
            if (const auto* error = std::get_if<engines::EngineManagerError>(&installed)) {
                result.message = error_message(*error);
                return result;
            }
            const auto& record = std::get<engines::InstalledEngineRecord>(installed);
            result.success = true;
            result.message = "Installed " + safe_text(record.metadata.id) + " " +
                             safe_text(record.metadata.version.value_or("version not listed")) +
                             "; refreshing inventory.";
            auto inventory = manager->list_engines();
            if (auto* entries = std::get_if<std::vector<engines::EngineInventoryEntry>>(&inventory))
                result.inventory = std::move(*entries);
            return result;
        });
    }

    void plan_remove() {
        const auto index = selected_index();
        if (index >= inventory_items_.size() || !inventory_items_[index].installed_path) return;
        const auto id = inventory_items_[index].metadata.id;
        pending_remove_plan_.reset();
        execute_remove_button_->deactivate();
        start_work(Action::plan_remove, [manager = manager_, id]() {
            Completion result;
            auto plan = manager->plan_remove(id);
            if (const auto* error = std::get_if<engines::EngineManagerError>(&plan)) {
                result.message = error_message(*error);
                return result;
            }
            result.success = true;
            result.message = "Removal plan is ready for explicit review.";
            result.remove_plan = std::get<engines::EngineRemovePlan>(std::move(plan));
            return result;
        });
    }

    void execute_remove() {
        if (!pending_remove_plan_) return;
        const auto& plan = *pending_remove_plan_;
        const std::string confirmation = "Remove the managed installation for " + safe_choice_text(plan.engine_id) + " " +
            safe_choice_text(plan.installed_version) + "?\n\nManaged path: " + safe_choice_text(path_utf8(plan.install_path)) +
            "\nReclaimable bytes: " + std::to_string(plan.reclaimable_bytes) +
            "\nThis action cannot be undone.";
        if (fl_choice(confirmation.c_str(), "Cancel", "Remove", nullptr) != 1) return;
        const auto accepted = *pending_remove_plan_;
        pending_remove_plan_.reset();
        start_work(Action::remove, [manager = manager_, accepted]() {
            Completion result;
            auto removed = manager->execute_remove(accepted);
            if (const auto* error = std::get_if<engines::EngineManagerError>(&removed)) {
                result.message = error_message(*error);
                return result;
            }
            result.success = std::get<bool>(removed);
            result.message = result.success ? "Managed engine removed; refreshing inventory." :
                                              "The managed engine was not removed.";
            auto inventory = manager->list_engines();
            if (auto* entries = std::get_if<std::vector<engines::EngineInventoryEntry>>(&inventory))
                result.inventory = std::move(*entries);
            return result;
        });
    }

    void activate_selected() {
        const auto index = selected_index();
        if (index >= inventory_items_.size() || !inventory_items_[index].installed_path) return;
        const auto id = inventory_items_[index].metadata.id;
        start_work(Action::activate, [manager = manager_, id]() {
            Completion result;
            auto activation = manager->activate(id);
            if (const auto* error = std::get_if<engines::EngineManagerError>(&activation)) {
                result.message = error_message(*error);
                return result;
            }
            result.success = true;
            result.message = "Read-only package lease opened; retaining the returned handle.";
            result.activation = std::get<engines::EngineActivation>(std::move(activation));
            return result;
        });
    }

    Fl_Tabs* parent_{};
    engines::EngineManager* manager_{};
    std::shared_ptr<engines::EngineSignatureTrustStore> signature_trust_;
    Fl_Group* page_{};
    Fl_Input* catalog_path_{};
    Fl_Input* package_path_{};
    Fl_Input* public_key_path_{};
    Fl_Input* signature_path_{};
    Fl_Browser* inventory_{};
    Fl_Multiline_Output* details_{};
    Fl_Box* status_{};
    Fl_Check_Button* accept_license_{};
    Fl_Button* refresh_button_{};
    Fl_Button* plan_install_button_{};
    Fl_Button* install_button_{};
    Fl_Button* remove_button_{};
    Fl_Button* execute_remove_button_{};
    Fl_Button* activate_button_{};
    Fl_Button* unload_button_{};
    Fl_Button* trust_key_button_{};
    Fl_Button* forget_key_button_{};
    std::vector<ActionContext*> contexts_;
    std::string storage_status_;
    std::vector<engines::EngineInventoryEntry> inventory_items_;
    std::optional<engines::EngineInstallPlan> pending_install_plan_;
    std::optional<engines::EngineRemovePlan> pending_remove_plan_;
    std::map<std::string, engines::EngineActivation> activations_;
    std::jthread worker_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
};

EngineManagerWorkspace::EngineManagerWorkspace(
    Fl_Tabs& parent_tabs, engines::EngineManager& manager,
    std::shared_ptr<engines::EngineSignatureTrustStore> signature_trust, std::string storage_status)
    : impl_(std::make_unique<Impl>(parent_tabs, manager, std::move(signature_trust), std::move(storage_status))) {}
EngineManagerWorkspace::~EngineManagerWorkspace() = default;

} // namespace nudglet::desktop
