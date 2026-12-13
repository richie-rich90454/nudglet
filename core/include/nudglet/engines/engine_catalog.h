// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/engines/engine_manager.h"

#include <cstddef>
#include <string_view>
#include <variant>
#include <vector>

namespace nudglet::engines {

inline constexpr std::size_t kEngineCatalogMaximumBytes = 16U << 20U;
inline constexpr std::size_t kEngineCatalogMaximumEntries = 4'096U;

// Parses a bounded, versioned JSON catalog. Parsing does not establish trust: callers must
// explicitly trust the local source before passing the returned entries to EngineManager.
[[nodiscard]] EngineManagerResult<std::vector<EngineMetadata>>
decode_engine_catalog_json(std::string_view catalog_json);

} // namespace nudglet::engines
