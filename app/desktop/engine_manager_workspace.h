// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>
#include <string>

class Fl_Tabs;

namespace nudglet::engines {
class EngineManager;
class EngineSignatureTrustStore;
}

namespace nudglet::desktop {

class EngineManagerWorkspace final {
  public:
    EngineManagerWorkspace(Fl_Tabs& parent_tabs, nudglet::engines::EngineManager& manager,
                          std::shared_ptr<nudglet::engines::EngineSignatureTrustStore> signature_trust,
                          std::string storage_status = {});
    ~EngineManagerWorkspace();

    EngineManagerWorkspace(const EngineManagerWorkspace&) = delete;
    EngineManagerWorkspace& operator=(const EngineManagerWorkspace&) = delete;
    EngineManagerWorkspace(EngineManagerWorkspace&&) = delete;
    EngineManagerWorkspace& operator=(EngineManagerWorkspace&&) = delete;

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
