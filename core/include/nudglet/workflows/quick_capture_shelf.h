// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace nudglet::workflows {

inline constexpr std::size_t kQuickShelfMaximumItems = 256U;
inline constexpr std::size_t kQuickShelfMaximumTextBytesPerItem = 1U << 20U;
inline constexpr std::size_t kQuickShelfMaximumAggregateTextBytes = 16U << 20U;
inline constexpr std::size_t kQuickShelfMaximumLabelBytes = 512U;
inline constexpr std::size_t kQuickShelfMaximumMediaTypeBytes = 128U;
inline constexpr std::chrono::seconds kQuickShelfMaximumRetention{30LL * 24LL * 60LL * 60LL};

enum class QuickShelfItemKind { file, url, image, text, operation_result };
using QuickShelfPayload = std::variant<std::filesystem::path, std::string>;

struct QuickShelfItem {
    std::string id;
    QuickShelfItemKind kind{QuickShelfItemKind::text};
    std::string label;
    std::string media_type;
    QuickShelfPayload payload;
    std::chrono::system_clock::time_point captured_at{};
    std::chrono::system_clock::time_point expires_at{};
    bool explicitly_retained{};
};

struct QuickCaptureShelf {
    std::vector<QuickShelfItem> items;
    std::uint64_t next_item_number{1U};
};

struct QuickShelfAddRequest {
    QuickShelfItemKind kind{QuickShelfItemKind::text};
    std::string label;
    std::string media_type;
    QuickShelfPayload payload;
    std::chrono::seconds retention{std::chrono::hours{24}};
    bool explicitly_retained{};
};

struct QuickShelfPruneReport {
    std::size_t removed_count{};
    std::size_t remaining_count{};
};

[[nodiscard]] OperationResult<std::string> add_quick_shelf_item(
    QuickCaptureShelf& shelf, QuickShelfAddRequest request,
    std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

[[nodiscard]] OperationResult<bool> remove_quick_shelf_item(QuickCaptureShelf& shelf,
                                                             std::string_view item_id);

[[nodiscard]] OperationResult<bool> retain_quick_shelf_item(
    QuickCaptureShelf& shelf, std::string_view item_id, std::chrono::seconds retention,
    std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

[[nodiscard]] QuickShelfPruneReport prune_quick_shelf(
    QuickCaptureShelf& shelf,
    std::chrono::system_clock::time_point now = std::chrono::system_clock::now()) noexcept;

[[nodiscard]] const char* to_string(QuickShelfItemKind kind) noexcept;

} // namespace nudglet::workflows
