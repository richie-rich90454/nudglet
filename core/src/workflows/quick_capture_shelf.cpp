// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workflows/quick_capture_shelf.h"
#include "nudglet/diagnostics/link_rescue.h"

#include <algorithm>
#include <limits>
#include <string_view>
#include <type_traits>
#include <utility>

namespace nudglet::workflows {
namespace {

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool valid_kind(QuickShelfItemKind kind) noexcept {
    switch (kind) {
    case QuickShelfItemKind::file:
    case QuickShelfItemKind::url:
    case QuickShelfItemKind::image:
    case QuickShelfItemKind::text:
    case QuickShelfItemKind::operation_result:
        return true;
    }
    return false;
}

[[nodiscard]] std::size_t text_bytes(const QuickCaptureShelf& shelf) noexcept {
    std::size_t bytes = 0U;
    for (const auto& item : shelf.items) {
        if (const auto* text = std::get_if<std::string>(&item.payload)) {
            if (text->size() > kQuickShelfMaximumAggregateTextBytes - bytes)
                return kQuickShelfMaximumAggregateTextBytes + 1U;
            bytes += text->size();
        }
    }
    return bytes;
}

[[nodiscard]] QuickShelfItem* find_item(QuickCaptureShelf& shelf, std::string_view item_id) noexcept {
    const auto found = std::find_if(shelf.items.begin(), shelf.items.end(),
                                    [item_id](const auto& item) { return item.id == item_id; });
    return found == shelf.items.end() ? nullptr : &*found;
}

[[nodiscard]] bool valid_time(std::chrono::system_clock::time_point now,
                              std::chrono::seconds retention) noexcept {
    if (retention <= std::chrono::seconds::zero() || retention > kQuickShelfMaximumRetention) return false;
    const auto duration = std::chrono::duration_cast<std::chrono::system_clock::duration>(retention);
    return now <= std::chrono::system_clock::time_point::max() - duration;
}

} // namespace

OperationResult<std::string> add_quick_shelf_item(QuickCaptureShelf& shelf, QuickShelfAddRequest request,
                                                   std::chrono::system_clock::time_point now) {
    if (!valid_kind(request.kind) || request.label.size() > kQuickShelfMaximumLabelBytes ||
        request.media_type.size() > kQuickShelfMaximumMediaTypeBytes ||
        request.label.find('\0') != std::string::npos || request.media_type.find('\0') != std::string::npos ||
        !valid_time(now, request.retention))
        return invalid("Quick shelf item metadata or retention is invalid.");
    if (shelf.items.size() >= kQuickShelfMaximumItems || shelf.next_item_number == 0U ||
        shelf.next_item_number == std::numeric_limits<std::uint64_t>::max())
        return invalid("Quick shelf is full or its item identifier space is exhausted.");

    std::size_t added_text_bytes = 0U;
    if (request.kind == QuickShelfItemKind::file || request.kind == QuickShelfItemKind::image) {
        const auto* path = std::get_if<std::filesystem::path>(&request.payload);
        if (path == nullptr || path->empty() || path->native().find(std::filesystem::path::value_type{}) !=
                                                   std::filesystem::path::string_type::npos)
            return invalid("File and image items require a non-empty local path reference.");
    } else {
        const auto* text = std::get_if<std::string>(&request.payload);
        if (text == nullptr || text->empty() || text->size() > kQuickShelfMaximumTextBytesPerItem ||
            text->find('\0') != std::string::npos)
            return invalid("Text, URL, and operation-result items require bounded non-empty text.");
        if (request.kind == QuickShelfItemKind::url) {
            if (text->size() > diagnostics::kLinkRescueMaximumUrlBytes)
                return invalid("Quick shelf URLs exceed the supported URL length.");
            const auto parsed = diagnostics::clean_link_url(*text, {false, false});
            if (std::holds_alternative<OperationError>(parsed))
                return invalid("Quick shelf URL items require a valid absolute HTTP(S) URL without embedded credentials.");
            *text = std::get<diagnostics::LinkRescueResult>(parsed).url;
        }
        added_text_bytes = text->size();
    }
    const auto existing_text_bytes = text_bytes(shelf);
    if (existing_text_bytes > kQuickShelfMaximumAggregateTextBytes ||
        added_text_bytes > kQuickShelfMaximumAggregateTextBytes - existing_text_bytes)
        return invalid("Quick shelf text storage exceeds its aggregate byte limit.");

    const auto item_number = shelf.next_item_number++;
    const auto id = std::string("capture-") + std::to_string(item_number);
    shelf.items.push_back({id, request.kind, std::move(request.label), std::move(request.media_type),
                           std::move(request.payload), now, now + request.retention,
                           request.explicitly_retained});
    return id;
}

OperationResult<bool> remove_quick_shelf_item(QuickCaptureShelf& shelf, std::string_view item_id) {
    if (item_id.empty() || item_id.size() > 64U) return invalid("Quick shelf item ID is invalid.");
    const auto found = std::find_if(shelf.items.begin(), shelf.items.end(),
                                    [item_id](const auto& item) { return item.id == item_id; });
    if (found == shelf.items.end()) return false;
    shelf.items.erase(found);
    return true;
}

OperationResult<bool> retain_quick_shelf_item(QuickCaptureShelf& shelf, std::string_view item_id,
                                               std::chrono::seconds retention,
                                               std::chrono::system_clock::time_point now) {
    if (!valid_time(now, retention)) return invalid("Quick shelf retention must be positive and at most 30 days.");
    auto* item = find_item(shelf, item_id);
    if (item == nullptr || item->expires_at <= now) return false;
    item->explicitly_retained = true;
    item->expires_at = now + retention;
    return true;
}

QuickShelfPruneReport prune_quick_shelf(QuickCaptureShelf& shelf,
                                        std::chrono::system_clock::time_point now) noexcept {
    const auto previous_count = shelf.items.size();
    shelf.items.erase(std::remove_if(shelf.items.begin(), shelf.items.end(),
                                     [now](const auto& item) { return item.expires_at <= now; }),
                      shelf.items.end());
    return {previous_count - shelf.items.size(), shelf.items.size()};
}

const char* to_string(QuickShelfItemKind kind) noexcept {
    switch (kind) {
    case QuickShelfItemKind::file: return "file";
    case QuickShelfItemKind::url: return "url";
    case QuickShelfItemKind::image: return "image";
    case QuickShelfItemKind::text: return "text";
    case QuickShelfItemKind::operation_result: return "operation_result";
    }
    return "unknown";
}

} // namespace nudglet::workflows
