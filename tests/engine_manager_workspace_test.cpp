// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/engine_manager_workspace.h"

#include "nudglet/engines/engine_manager.h"
#include "nudglet/engines/engine_signature_trust_store.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

namespace engines = nudglet::engines;

class TemporaryDirectory final {
  public:
    TemporaryDirectory() {
        static std::atomic<unsigned long long> sequence{};
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("nudglet-engine-workspace-" + std::to_string(nonce) + "-" +
                 std::to_string(sequence.fetch_add(1U)));
        std::filesystem::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  private:
    std::filesystem::path path_;
};

void write_file(const std::filesystem::path& path, std::string_view bytes) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    REQUIRE(output.good());
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(output.good());
}

// Read-only stand-in for the managed engine store. Any attempted write is counted and
// refused so the workspace tests can prove planning and browsing never mutate engine files.
class MemoryEngineStore final : public engines::EngineStore {
  public:
    explicit MemoryEngineStore(std::filesystem::path root) : root_(std::move(root)) {
        std::filesystem::create_directories(root_);
    }

    [[nodiscard]] std::filesystem::path install_root() const override { return root_; }

    [[nodiscard]] engines::EngineManagerResult<std::vector<engines::InstalledEngineRecord>>
    list_installed() const override {
        ++list_calls;
        return installed;
    }

    [[nodiscard]] engines::EngineManagerResult<engines::InstalledEngineRecord>
    install(const engines::EngineInstallPlan&, const engines::EngineMetadata&) override {
        ++install_calls;
        return engines::EngineManagerError{engines::EngineManagerErrorCode::unavailable,
                                           "The focused workspace test does not write engine files."};
    }

    [[nodiscard]] engines::EngineManagerResult<bool>
    remove(const engines::EngineRemovePlan&) override {
        ++remove_calls;
        return engines::EngineManagerError{engines::EngineManagerErrorCode::unavailable,
                                           "The focused workspace test does not remove engine files."};
    }

    [[nodiscard]] engines::EngineManagerResult<std::shared_ptr<void>>
    activate(const engines::InstalledEngineRecord&) override {
        ++activate_calls;
        return std::static_pointer_cast<void>(std::make_shared<int>(7));
    }

    std::vector<engines::InstalledEngineRecord> installed;
    mutable std::size_t list_calls{};
    unsigned install_calls{};
    unsigned remove_calls{};
    unsigned activate_calls{};

  private:
    std::filesystem::path root_;
};

[[nodiscard]] engines::EngineManagerOptions deterministic_options() {
    engines::EngineManagerOptions options;
    options.free_space_reserve_bytes = 40U;
    options.available_space =
        [](const std::filesystem::path&) -> engines::EngineManagerResult<std::uint64_t> {
        return std::uint64_t{1} << 40U;
    };
    return options;
}

[[nodiscard]] engines::EngineMetadata make_metadata(
    std::string id, std::string display_name,
    std::string checksum = std::string(64U, 'a')) {
    engines::EngineMetadata metadata;
    metadata.id = std::move(id);
    metadata.kind = engines::EngineKind::other;
    metadata.display_name = std::move(display_name);
    metadata.description = "Synthetic engine metadata for a focused workspace test.";
    metadata.version = "1.0.0";
    metadata.package_size_bytes = 3U;
    metadata.installed_size_bytes = 100U;
    metadata.license = engines::EngineLicense{
        .identifier = "fixture-license",
        .display_name = "Fixture License",
        .full_text = std::string("Fixture license terms supplied by the test."),
        .information_url = std::nullopt};
    metadata.dependencies = std::vector<engines::EngineDependency>{};
    if (const auto platform = engines::EngineManager::current_platform()) {
        metadata.supported_platforms = std::vector<engines::EnginePlatform>{*platform};
    } else {
        metadata.supported_platforms = std::vector<engines::EnginePlatform>{};
    }
    metadata.capabilities = std::vector<std::string>{"fixture-capability"};
    metadata.checksum = engines::EngineChecksum{"sha256", std::move(checksum)};
    return metadata;
}

void add_signature(engines::EngineMetadata& metadata) {
    metadata.signature = engines::EngineSignatureMetadata{
        .format = "ed25519-detached-raw-v1",
        .expected_signer = "Fixture Publisher",
        .expected_key_id = std::string("fixture-key-id"),
        .signature_sha256 = std::nullopt};
}

void add_installed(const std::shared_ptr<MemoryEngineStore>& store,
                   const engines::EngineMetadata& metadata) {
    const auto install_path = store->install_root() / metadata.id / *metadata.version;
    std::filesystem::create_directories(install_path);
    store->installed.push_back(engines::InstalledEngineRecord{
        .metadata = metadata,
        .install_path = install_path,
        .installed_size_bytes = *metadata.installed_size_bytes,
        .verification = engines::EngineVerificationRecord{
            *metadata.checksum, engines::EngineSignatureState::not_provided, std::nullopt}});
}

struct EngineFixture {
    TemporaryDirectory temporary;
    std::shared_ptr<MemoryEngineStore> store =
        std::make_shared<MemoryEngineStore>(temporary.path() / "managed-engines");
    engines::EngineManager manager{store, deterministic_options()};
};

[[nodiscard]] Fl_Group& workspace_page(Fl_Tabs& tabs) {
    REQUIRE(tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(tabs.child(0));
    REQUIRE(page != nullptr);
    return *page;
}

template <typename Widget>
Widget* find_widget(Fl_Group& group, std::string_view exact_label = {}) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* match = dynamic_cast<Widget*>(child); match != nullptr) {
            const char* label = child->label();
            if (exact_label.empty() || (label != nullptr && exact_label == label)) return match;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* match = find_widget<Widget>(*nested, exact_label); match != nullptr) return match;
        }
    }
    return nullptr;
}

[[nodiscard]] Fl_Button& button(Fl_Group& page, std::string_view label) {
    auto* found = find_widget<Fl_Button>(page, label);
    REQUIRE(found != nullptr);
    return *found;
}

[[nodiscard]] Fl_Box* status_box(Fl_Group& group) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* box = dynamic_cast<Fl_Box*>(child);
            box != nullptr && box->label() != nullptr &&
            std::string_view(box->label()).starts_with("Status: ")) {
            return box;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* box = status_box(*nested); box != nullptr) return box;
        }
    }
    return nullptr;
}

template <typename Predicate>
[[nodiscard]] bool pump_until(Predicate predicate,
                              std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        Fl::check();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    Fl::check();
    return predicate();
}

[[nodiscard]] std::string_view details_text(Fl_Multiline_Output& details) {
    const char* value = details.value();
    return value == nullptr ? std::string_view{} : std::string_view(value);
}

} // namespace

TEST_CASE("Engine Manager workspace builds a gated page without touching the injected store") {
    EngineFixture fixture;
    auto trust = std::make_shared<engines::EngineSignatureTrustStore>();
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::EngineManagerWorkspace workspace(tabs, fixture.manager, trust);

    auto& page = workspace_page(tabs);
    CHECK(std::string_view(page.label()) == "Engine Manager");
    CHECK(find_widget<Fl_Box>(page, "Local Engine Manager") != nullptr);
    auto* inventory = find_widget<Fl_Browser>(page);
    REQUIRE(inventory != nullptr);
    CHECK(inventory->size() == 0);

    CHECK(button(page, "Refresh inventory").active());
    CHECK_FALSE(button(page, "Plan installation").active());
    CHECK_FALSE(button(page, "Confirm and install").active());
    CHECK_FALSE(button(page, "Plan removal").active());
    CHECK_FALSE(button(page, "Confirm removal").active());
    CHECK_FALSE(button(page, "Activate").active());
    CHECK_FALSE(button(page, "Unload").active());
    CHECK_FALSE(button(page, "Trust key for this session").active());
    CHECK_FALSE(button(page, "Forget session key").active());

    // Construction and page building never consult or mutate the engine store.
    CHECK(fixture.store->list_calls == 0U);
    CHECK(fixture.store->install_calls == 0U);
    CHECK(fixture.store->remove_calls == 0U);
    CHECK(fixture.store->activate_calls == 0U);

    auto* status = status_box(page);
    REQUIRE(status != nullptr);
    CHECK(std::string_view(status->label()) ==
          "Status: no catalog has been trusted for this session.");
}

TEST_CASE("Engine Manager workspace reports injected storage unavailability in its status") {
    EngineFixture fixture;
    auto trust = std::make_shared<engines::EngineSignatureTrustStore>();
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::EngineManagerWorkspace workspace(
        tabs, fixture.manager, trust, "disk quota exhausted for the engine root");

    auto& page = workspace_page(tabs);
    auto* status = status_box(page);
    REQUIRE(status != nullptr);
    CHECK(std::string_view(status->label()) ==
          "Status: engine storage is unavailable: disk quota exhausted for the engine root");
}

TEST_CASE("Engine Manager workspace refreshes inventory and license details from injected state") {
    EngineFixture fixture;
    auto installed = make_metadata("aaa-installed", "Installed Fixture Engine");
    auto available = make_metadata("bbb-available", "Available Fixture Engine");
    REQUIRE(std::get<bool>(fixture.manager.replace_catalog({installed, available})));
    add_installed(fixture.store, installed);
    auto trust = std::make_shared<engines::EngineSignatureTrustStore>();
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::EngineManagerWorkspace workspace(tabs, fixture.manager, trust);

    auto& page = workspace_page(tabs);
    auto* inventory = find_widget<Fl_Browser>(page);
    auto* details = find_widget<Fl_Multiline_Output>(page);
    REQUIRE(inventory != nullptr);
    REQUIRE(details != nullptr);
    REQUIRE(inventory->size() == 0);

    button(page, "Refresh inventory").do_callback();
    REQUIRE(pump_until([&] { return inventory->size() == 2; }));

    CHECK(std::string_view(inventory->text(1)).find("Installed Fixture Engine") != std::string_view::npos);
    CHECK(std::string_view(inventory->text(2)).find("Available Fixture Engine") != std::string_view::npos);
    // The first row is selected automatically and its metadata is rendered read-only.
    REQUIRE(inventory->value() == 1);
    const auto rendered = details_text(*details);
    CHECK(rendered.find("License: Fixture License (fixture-license)") != std::string_view::npos);
    CHECK(rendered.find("Installed locally: yes") != std::string_view::npos);

    auto* status = status_box(page);
    REQUIRE(status != nullptr);
    CHECK(std::string_view(status->label()) ==
          "Status: Inventory refreshed. No engine was activated.");
    CHECK(fixture.store->install_calls == 0U);
    CHECK(fixture.store->remove_calls == 0U);
    CHECK(fixture.store->activate_calls == 0U);
}

TEST_CASE("Engine Manager workspace gates removal, activation, and key trust on the selection") {
    EngineFixture fixture;
    auto installed = make_metadata("aaa-installed", "Installed Signed Engine");
    add_signature(installed);
    auto unsigned_entry = make_metadata("bbb-unsigned", "Unsigned Engine");
    auto signed_entry = make_metadata("ccc-signed", "Signed Engine");
    add_signature(signed_entry);
    REQUIRE(std::get<bool>(
        fixture.manager.replace_catalog({installed, unsigned_entry, signed_entry})));
    add_installed(fixture.store, installed);
    auto trust = std::make_shared<engines::EngineSignatureTrustStore>();
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::EngineManagerWorkspace workspace(tabs, fixture.manager, trust);

    auto& page = workspace_page(tabs);
    auto* inventory = find_widget<Fl_Browser>(page);
    auto* details = find_widget<Fl_Multiline_Output>(page);
    auto* license_acceptance = find_widget<Fl_Check_Button>(page);
    REQUIRE(inventory != nullptr);
    REQUIRE(details != nullptr);
    REQUIRE(license_acceptance != nullptr);
    button(page, "Refresh inventory").do_callback();
    REQUIRE(pump_until([&] { return inventory->size() == 3; }));

    // Installed signed engine: removal, activation, and key trust are offered.
    inventory->value(1);
    inventory->do_callback();
    CHECK(button(page, "Plan installation").active());
    CHECK(button(page, "Plan removal").active());
    CHECK(button(page, "Activate").active());
    CHECK(button(page, "Trust key for this session").active());
    CHECK(button(page, "Forget session key").active());
    CHECK_FALSE(button(page, "Confirm and install").active());
    CHECK_FALSE(button(page, "Confirm removal").active());
    CHECK(license_acceptance->value() == 0);

    // Available engine without signature metadata: only planning is offered.
    inventory->value(2);
    inventory->do_callback();
    CHECK(button(page, "Plan installation").active());
    CHECK_FALSE(button(page, "Plan removal").active());
    CHECK_FALSE(button(page, "Activate").active());
    CHECK_FALSE(button(page, "Trust key for this session").active());
    CHECK_FALSE(button(page, "Forget session key").active());
    CHECK(details_text(*details).find("Signature: no signature metadata supplied") !=
          std::string_view::npos);

    // Available signed engine: key trust is offered without removal or activation.
    inventory->value(3);
    inventory->do_callback();
    CHECK_FALSE(button(page, "Plan removal").active());
    CHECK_FALSE(button(page, "Activate").active());
    CHECK(button(page, "Trust key for this session").active());
    CHECK(details_text(*details).find("Key ID: fixture-key-id") != std::string_view::npos);

    CHECK(fixture.store->install_calls == 0U);
    CHECK(fixture.store->remove_calls == 0U);
    CHECK(fixture.store->activate_calls == 0U);
}

TEST_CASE("Engine Manager workspace refuses key trust without an injected trust store") {
    EngineFixture fixture;
    auto signed_entry = make_metadata("aaa-signed", "Signed Engine");
    add_signature(signed_entry);
    REQUIRE(std::get<bool>(fixture.manager.replace_catalog({signed_entry})));
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::EngineManagerWorkspace workspace(
        tabs, fixture.manager, std::shared_ptr<engines::EngineSignatureTrustStore>{});

    auto& page = workspace_page(tabs);
    auto* inventory = find_widget<Fl_Browser>(page);
    REQUIRE(inventory != nullptr);
    button(page, "Refresh inventory").do_callback();
    REQUIRE(pump_until([&] { return inventory->size() == 1; }));

    inventory->value(1);
    inventory->do_callback();
    CHECK(button(page, "Plan installation").active());
    CHECK_FALSE(button(page, "Trust key for this session").active());
    CHECK_FALSE(button(page, "Forget session key").active());
}

TEST_CASE("Engine Manager workspace plans removal without executing it") {
    EngineFixture fixture;
    auto installed = make_metadata("aaa-installed", "Installed Fixture Engine");
    REQUIRE(std::get<bool>(fixture.manager.replace_catalog({installed})));
    add_installed(fixture.store, installed);
    auto trust = std::make_shared<engines::EngineSignatureTrustStore>();
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::EngineManagerWorkspace workspace(tabs, fixture.manager, trust);

    auto& page = workspace_page(tabs);
    auto* inventory = find_widget<Fl_Browser>(page);
    auto* details = find_widget<Fl_Multiline_Output>(page);
    REQUIRE(inventory != nullptr);
    REQUIRE(details != nullptr);
    button(page, "Refresh inventory").do_callback();
    REQUIRE(pump_until([&] { return inventory->size() == 1; }));

    auto& confirm_removal = button(page, "Confirm removal");
    REQUIRE_FALSE(confirm_removal.active());
    button(page, "Plan removal").do_callback();
    REQUIRE(pump_until([&] { return confirm_removal.active(); }));

    CHECK(details_text(*details).find("Removal plan for aaa-installed 1.0.0.") !=
          std::string_view::npos);
    auto* status = status_box(page);
    REQUIRE(status != nullptr);
    CHECK(std::string_view(status->label()) ==
          "Status: review the removal target and then explicitly confirm removal.");
    // A plan alone never removes managed files.
    CHECK(fixture.store->remove_calls == 0U);
    CHECK(fixture.store->install_calls == 0U);
}

TEST_CASE("Engine Manager workspace activates only on an explicit action and retains the lease") {
    EngineFixture fixture;
    auto installed = make_metadata("aaa-installed", "Installed Fixture Engine");
    REQUIRE(std::get<bool>(fixture.manager.replace_catalog({installed})));
    add_installed(fixture.store, installed);
    auto trust = std::make_shared<engines::EngineSignatureTrustStore>();
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::EngineManagerWorkspace workspace(tabs, fixture.manager, trust);

    auto& page = workspace_page(tabs);
    auto* inventory = find_widget<Fl_Browser>(page);
    REQUIRE(inventory != nullptr);
    button(page, "Refresh inventory").do_callback();
    REQUIRE(pump_until([&] { return inventory->size() == 1; }));

    auto& unload = button(page, "Unload");
    REQUIRE_FALSE(unload.active());
    auto* status = status_box(page);
    REQUIRE(status != nullptr);
    button(page, "Activate").do_callback();
    REQUIRE(pump_until([&] {
        return std::string_view(status->label()).find("read-only package lease opened for") !=
               std::string_view::npos;
    }));

    CHECK(fixture.store->activate_calls == 1U);
    // The lease is retained by the workspace, so a later UI update offers Unload.
    inventory->do_callback();
    CHECK(unload.active());
    CHECK(fixture.store->install_calls == 0U);
    CHECK(fixture.store->remove_calls == 0U);
}

TEST_CASE("Engine Manager workspace requires a package and license acceptance before planning") {
    EngineFixture fixture;
    // SHA-256 of "abc", so a real local package can satisfy the manager's digest preflight.
    constexpr std::string_view package_bytes = "abc";
    constexpr std::string_view package_sha256 =
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    auto installable =
        make_metadata("aaa-installable", "Installable Fixture Engine", std::string(package_sha256));
    REQUIRE(std::get<bool>(fixture.manager.replace_catalog({installable})));
    const auto package = fixture.temporary.path() / "package.bin";
    write_file(package, package_bytes);
    auto trust = std::make_shared<engines::EngineSignatureTrustStore>();
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::EngineManagerWorkspace workspace(tabs, fixture.manager, trust);

    auto& page = workspace_page(tabs);
    auto* inventory = find_widget<Fl_Browser>(page);
    auto* package_input = find_widget<Fl_Input>(page, "Package");
    auto* license_acceptance = find_widget<Fl_Check_Button>(page);
    auto* details = find_widget<Fl_Multiline_Output>(page);
    REQUIRE(inventory != nullptr);
    REQUIRE(package_input != nullptr);
    REQUIRE(license_acceptance != nullptr);
    REQUIRE(details != nullptr);
    button(page, "Refresh inventory").do_callback();
    REQUIRE(pump_until([&] { return inventory->size() == 1; }));

    auto* status = status_box(page);
    REQUIRE(status != nullptr);
    auto& confirm_install = button(page, "Confirm and install");
    REQUIRE_FALSE(confirm_install.active());

    // No package selected: planning is refused before any manager call.
    button(page, "Plan installation").do_callback();
    CHECK(std::string_view(status->label()) ==
          "Status: choose a local package file before planning an installation.");
    CHECK_FALSE(confirm_install.active());
    CHECK(fixture.store->install_calls == 0U);

    // Package selected but the exact license is not accepted yet.
    const auto package_utf8 = package.lexically_normal().u8string();
    const std::string package_text(reinterpret_cast<const char*>(package_utf8.data()),
                                   package_utf8.size());
    package_input->value(package_text.c_str());
    button(page, "Plan installation").do_callback();
    CHECK(std::string_view(status->label()) ==
          "Status: review and accept the exact license identifier before planning.");
    CHECK_FALSE(confirm_install.active());
    CHECK(fixture.store->install_calls == 0U);

    // Explicit acceptance produces a plan and enables confirmation, still without writes.
    license_acceptance->value(1);
    button(page, "Plan installation").do_callback();
    REQUIRE(pump_until([&] { return confirm_install.active(); }));
    CHECK(details_text(*details).find("Installation plan prepared for aaa-installable 1.0.0.") !=
          std::string_view::npos);
    CHECK(fixture.store->install_calls == 0U);
}
