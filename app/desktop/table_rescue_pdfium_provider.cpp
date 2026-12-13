// SPDX-License-Identifier: GPL-3.0-only
#include "table_rescue_pdfium_provider.h"

#include "nudglet/platform/private_temporary_workspace.h"
#include "nudglet/platform/user_directories.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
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

namespace diag = diagnostics;
using workers::PdfiumPageTextLayout;
using workers::PdfiumTextLayoutSpan;

constexpr std::size_t kMaximumPdfPages = workers::kPdfiumWorkerMaximumPages;
constexpr std::size_t kMaximumLayoutLinesPerPage = 10'000U;
constexpr std::size_t kMaximumRowsPerCandidate = 2'000U;
constexpr std::size_t kMaximumColumnsPerCandidate = 64U;
constexpr std::size_t kMaximumCandidatesPerPage = 100U;

[[nodiscard]] OperationError provider_error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationResult<std::monostate> write_private_pdf(
    const std::filesystem::path& path, std::span<const std::byte> bytes,
    std::stop_token cancellation) {
#if defined(_WIN32)
    const auto file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OPEN_REPARSE_POINT |
                                      FILE_FLAG_WRITE_THROUGH,
                                  nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return provider_error(GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS
                                  ? OperationErrorCode::invalid_input
                                  : OperationErrorCode::io_error,
                              "The private PDF staging file could not be created.");
    }
    bool okay = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            okay = false;
            break;
        }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset,
                                                                     std::numeric_limits<DWORD>::max()));
        DWORD written{};
        if (WriteFile(file, bytes.data() + offset, amount, &written, nullptr) == 0 || written != amount) {
            okay = false;
            break;
        }
        offset += written;
    }
    if (okay && FlushFileBuffers(file) == 0) okay = false;
    CloseHandle(file);
    if (!okay) {
        DeleteFileW(path.c_str());
        return provider_error(cancellation.stop_requested() ? OperationErrorCode::cancelled
                                                            : OperationErrorCode::io_error,
                              cancellation.stop_requested() ? "PDF evidence extraction was cancelled."
                                                            : "The PDF could not be staged privately.");
    }
#else
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                            S_IRUSR | S_IWUSR);
    if (file < 0) {
        return provider_error(errno == EEXIST ? OperationErrorCode::invalid_input
                                              : OperationErrorCode::io_error,
                              "The private PDF staging file could not be created.");
    }
    std::size_t offset = 0U;
    bool okay = true;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            okay = false;
            break;
        }
        const auto written = ::write(file, bytes.data() + offset, bytes.size() - offset);
        if (written < 0) {
            if (errno == EINTR) continue;
            okay = false;
            break;
        }
        if (written == 0) {
            okay = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (okay && ::fsync(file) != 0) okay = false;
    if (::close(file) != 0) okay = false;
    if (!okay) {
        static_cast<void>(std::filesystem::remove(path));
        return provider_error(cancellation.stop_requested() ? OperationErrorCode::cancelled
                                                            : OperationErrorCode::io_error,
                              cancellation.stop_requested() ? "PDF evidence extraction was cancelled."
                                                            : "The PDF could not be staged privately.");
    }
#endif
    return std::monostate{};
}

struct TextLine {
    std::uint32_t index{};
    double top{};
    double bottom{};
    std::vector<const PdfiumTextLayoutSpan*> spans;
};

struct ColumnAnchor {
    double x{};
    std::size_t samples{};
    std::set<std::uint32_t> lines;
};

struct AssignedSpan {
    const PdfiumTextLayoutSpan* span{};
    std::size_t column{};
};

struct ParsedLine {
    const TextLine* line{};
    std::vector<AssignedSpan> spans;
    std::size_t populated_columns{};
};

struct CellAccumulator {
    std::string text;
    std::optional<diag::TableRescueRect> bounds;
};

[[nodiscard]] std::vector<ColumnAnchor> find_column_anchors(
    const std::vector<TextLine>& lines, double alignment_tolerance,
    double minimum_separation) {
    struct Position { double x; std::uint32_t line; };
    std::vector<Position> positions;
    for (const auto& line : lines) {
        for (const auto* span : line.spans) positions.push_back({span->x_points, line.index});
    }
    std::sort(positions.begin(), positions.end(), [](const Position& left, const Position& right) {
        if (left.x != right.x) return left.x < right.x;
        return left.line < right.line;
    });

    std::vector<ColumnAnchor> clustered;
    for (const auto& position : positions) {
        if (clustered.empty() || position.x - clustered.back().x > alignment_tolerance) {
            clustered.push_back({position.x, 1U, {position.line}});
            continue;
        }
        auto& cluster = clustered.back();
        const auto previous_count = static_cast<double>(cluster.samples);
        cluster.x = (cluster.x * previous_count + position.x) / (previous_count + 1.0);
        ++cluster.samples;
        cluster.lines.insert(position.line);
    }
    std::erase_if(clustered, [](const ColumnAnchor& anchor) { return anchor.lines.size() < 2U; });

    std::vector<ColumnAnchor> separated;
    for (auto& anchor : clustered) {
        if (!separated.empty() && anchor.x - separated.back().x < minimum_separation) {
            auto& previous = separated.back();
            const auto left_weight = static_cast<double>(previous.samples);
            const auto right_weight = static_cast<double>(anchor.samples);
            previous.x = (previous.x * left_weight + anchor.x * right_weight) / (left_weight + right_weight);
            previous.samples += anchor.samples;
            previous.lines.insert(anchor.lines.begin(), anchor.lines.end());
        } else {
            separated.push_back(std::move(anchor));
        }
    }
    if (separated.size() > kMaximumColumnsPerCandidate) {
        std::stable_sort(separated.begin(), separated.end(), [](const ColumnAnchor& left,
                                                               const ColumnAnchor& right) {
            if (left.lines.size() != right.lines.size()) return left.lines.size() > right.lines.size();
            return left.x < right.x;
        });
        separated.resize(kMaximumColumnsPerCandidate);
        std::sort(separated.begin(), separated.end(), [](const ColumnAnchor& left,
                                                         const ColumnAnchor& right) {
            return left.x < right.x;
        });
    }
    return separated;
}

[[nodiscard]] std::size_t nearest_anchor(double x, const std::vector<ColumnAnchor>& anchors,
                                        double tolerance) {
    const auto next = std::lower_bound(anchors.begin(), anchors.end(), x,
        [](const ColumnAnchor& anchor, double value) { return anchor.x < value; });
    std::optional<std::size_t> best;
    double distance = tolerance;
    if (next != anchors.end()) {
        const auto index = static_cast<std::size_t>(next - anchors.begin());
        const auto candidate = std::abs(next->x - x);
        if (candidate <= distance) { best = index; distance = candidate; }
    }
    if (next != anchors.begin()) {
        const auto previous = std::prev(next);
        const auto index = static_cast<std::size_t>(previous - anchors.begin());
        const auto candidate = std::abs(previous->x - x);
        if (candidate <= distance) best = index;
    }
    return best.value_or(anchors.size());
}

[[nodiscard]] std::vector<ParsedLine> assign_lines(const std::vector<TextLine>& lines,
                                                    const std::vector<ColumnAnchor>& anchors,
                                                    double alignment_tolerance) {
    std::vector<ParsedLine> parsed;
    parsed.reserve(lines.size());
    for (const auto& line : lines) {
        ParsedLine row;
        row.line = &line;
        row.spans.reserve(line.spans.size());
        std::size_t current_column = 0U;
        bool have_column = false;
        std::set<std::size_t> populated;
        for (const auto* span : line.spans) {
            const auto anchor = nearest_anchor(span->x_points, anchors, alignment_tolerance);
            if (anchor < anchors.size()) {
                current_column = anchor;
                have_column = true;
            } else if (!have_column) {
                current_column = 0U;
                have_column = true;
            }
            row.spans.push_back({span, current_column});
            populated.insert(current_column);
        }
        row.populated_columns = populated.size();
        parsed.push_back(std::move(row));
    }
    return parsed;
}

[[nodiscard]] std::string join_cell_spans(const std::vector<AssignedSpan>& spans,
                                          std::size_t column,
                                          std::optional<diag::TableRescueRect>& bounds) {
    std::string text;
    double previous_right = -1.0;
    for (const auto& assigned : spans) {
        if (assigned.column != column) continue;
        const auto& span = *assigned.span;
        if (text.size() > diag::kTableRescueHardMaximumTextBytesPerCell - span.text_utf8.size()) break;
        if (!text.empty() && span.x_points > previous_right + 0.75) text.push_back(' ');
        text.append(span.text_utf8);
        previous_right = span.x_points + span.width_points;
        const diag::TableRescueRect span_bounds{span.x_points, span.y_points,
                                                 span.width_points, span.height_points};
        if (!bounds) bounds = span_bounds;
        else {
            const auto right = std::max(bounds->x + bounds->width, span_bounds.x + span_bounds.width);
            const auto bottom = std::max(bounds->y + bounds->height, span_bounds.y + span_bounds.height);
            bounds->x = std::min(bounds->x, span_bounds.x);
            bounds->y = std::min(bounds->y, span_bounds.y);
            bounds->width = right - bounds->x;
            bounds->height = bottom - bounds->y;
        }
    }
    return text;
}

[[nodiscard]] std::vector<std::vector<diag::TableRescueCellEvidence>> make_candidate_rows(
    const std::vector<ParsedLine>& rows, std::size_t first, std::size_t last,
    std::size_t columns) {
    std::vector<std::vector<diag::TableRescueCellEvidence>> result;
    result.reserve(last - first);
    for (std::size_t row_index = first; row_index < last; ++row_index) {
        std::vector<diag::TableRescueCellEvidence> row;
        row.reserve(columns);
        for (std::size_t column = 0U; column < columns; ++column) {
            std::optional<diag::TableRescueRect> bounds;
            auto text = join_cell_spans(rows[row_index].spans, column, bounds);
            row.push_back({std::move(text), bounds, std::nullopt});
        }
        result.push_back(std::move(row));
    }
    return result;
}

void add_geometry_boundaries(diag::TableRescueCandidateEvidence& candidate,
                             const std::vector<ParsedLine>& rows, std::size_t first,
                             std::size_t last, const std::vector<ColumnAnchor>& anchors) {
    std::vector<double> row_centers;
    row_centers.reserve(last - first);
    double top = std::numeric_limits<double>::max();
    double bottom = 0.0;
    double left = std::numeric_limits<double>::max();
    double right = 0.0;
    for (std::size_t row = first; row < last; ++row) {
        const auto center = (rows[row].line->top + rows[row].line->bottom) * 0.5;
        row_centers.push_back(center);
        top = std::min(top, rows[row].line->top);
        bottom = std::max(bottom, rows[row].line->bottom);
        for (const auto& assigned : rows[row].spans) {
            left = std::min(left, assigned.span->x_points);
            right = std::max(right, assigned.span->x_points + assigned.span->width_points);
        }
    }
    if (row_centers.empty() || !std::isfinite(top) || !std::isfinite(bottom) ||
        !std::isfinite(left) || !std::isfinite(right) || bottom <= top || right <= left) return;

    candidate.row_boundaries.push_back({top, 0.5});
    for (std::size_t row = 1U; row < row_centers.size(); ++row) {
        const auto boundary = (row_centers[row - 1U] + row_centers[row]) * 0.5;
        if (boundary > *candidate.row_boundaries.back().position)
            candidate.row_boundaries.push_back({boundary, 0.5});
    }
    if (bottom > *candidate.row_boundaries.back().position)
        candidate.row_boundaries.push_back({bottom, 0.5});

    candidate.column_boundaries.push_back({left, 0.5});
    for (std::size_t column = 1U; column < anchors.size(); ++column) {
        const auto boundary = (anchors[column - 1U].x + anchors[column].x) * 0.5;
        if (boundary > *candidate.column_boundaries.back().position && boundary < right)
            candidate.column_boundaries.push_back({boundary, 0.5});
    }
    if (right > *candidate.column_boundaries.back().position)
        candidate.column_boundaries.push_back({right, 0.5});
}

[[nodiscard]] OperationResult<std::vector<diag::TableRescueCandidateEvidence>>
extract_page_candidates(const PdfiumPageTextLayout& layout, std::size_t page_number,
                       std::string_view source_reference, std::size_t maximum_candidates,
                       std::size_t maximum_total_cells, std::size_t& total_cells) {
    std::map<std::uint32_t, TextLine> line_map;
    std::vector<double> heights;
    for (const auto& span : layout.spans) {
        auto [iterator, inserted] = line_map.try_emplace(span.line_index,
            TextLine{span.line_index, span.y_points,
                     span.y_points + span.height_points, {}});
        auto& line = iterator->second;
        if (!inserted) {
            line.top = std::min(line.top, span.y_points);
            line.bottom = std::max(line.bottom, span.y_points + span.height_points);
        }
        line.spans.push_back(&span);
        heights.push_back(span.height_points);
    }
    if (line_map.empty() || line_map.size() > kMaximumLayoutLinesPerPage) return std::vector<diag::TableRescueCandidateEvidence>{};
    std::vector<TextLine> lines;
    lines.reserve(line_map.size());
    for (auto& [index, line] : line_map) {
        static_cast<void>(index);
        std::sort(line.spans.begin(), line.spans.end(), [](const auto* left, const auto* right) {
            return left->x_points < right->x_points;
        });
        lines.push_back(std::move(line));
    }
    std::sort(heights.begin(), heights.end());
    const auto median_height = heights[heights.size() / 2U];
    const double alignment_tolerance = std::max(4.0, median_height * 0.9);
    const double minimum_column_separation = std::max(12.0, median_height * 1.6);
    const auto anchors = find_column_anchors(lines, alignment_tolerance,
                                             minimum_column_separation);
    if (anchors.size() < 2U) return std::vector<diag::TableRescueCandidateEvidence>{};
    const auto parsed = assign_lines(lines, anchors, alignment_tolerance * 1.5);

    std::vector<diag::TableRescueCandidateEvidence> candidates;
    const double maximum_row_gap = std::max(16.0, median_height * 3.5);
    std::size_t first = 0U;
    while (first < parsed.size() && candidates.size() < maximum_candidates) {
        while (first < parsed.size() && parsed[first].populated_columns < 2U) ++first;
        if (first == parsed.size()) break;
        std::size_t last = first + 1U;
        while (last < parsed.size() && parsed[last].populated_columns >= 2U &&
               parsed[last].line->top - parsed[last - 1U].line->bottom <= maximum_row_gap) {
            ++last;
        }
        const auto row_count = last - first;
        const auto column_count = anchors.size();
        if (row_count >= 2U && row_count <= kMaximumRowsPerCandidate &&
            column_count <= kMaximumColumnsPerCandidate &&
            row_count <= maximum_total_cells / std::max<std::size_t>(column_count, 1U) &&
            total_cells <= maximum_total_cells - row_count * column_count) {
            diag::TableRescueCandidateEvidence candidate;
            candidate.source_reference = std::string(source_reference) + ", page " +
                std::to_string(page_number) + ", aligned positioned-text heuristic";
            if (layout.truncated) candidate.source_reference.append(" (page text truncated)");
            candidate.page_number = page_number;
            candidate.source_kind = diag::TableRescueSourceKind::pdf_document;
            candidate.expected_column_count = column_count;
            candidate.rows = make_candidate_rows(parsed, first, last, column_count);
            add_geometry_boundaries(candidate, parsed, first, last, anchors);
            candidates.push_back(std::move(candidate));
            total_cells += row_count * column_count;
        }
        first = last;
    }
    return candidates;
}

[[nodiscard]] OperationResult<std::filesystem::path> private_data_root(
    const std::filesystem::path& configured_root) {
    if (!configured_root.empty()) return platform::ensure_private_directory(configured_root);
    return platform::ensure_user_application_directory(platform::ApplicationDirectoryKind::cache);
}

} // namespace

TableRescuePdfiumProvider make_table_rescue_pdfium_provider(
    workers::PdfiumWorkerClientOptions worker_options,
    std::filesystem::path private_data_root_path) {
    TableRescuePdfiumProvider result;
    result.coverage_notes = {
        "PDF candidates use native PDF text positions from the separately installed local PDFium worker; this provider does not OCR scanned pages.",
        "Column and row groupings are alignment heuristics. Review every cell and boundary; aligned prose can be suggested as a table.",
        "Pages are processed in order. PDFium text-layout limits and any truncated page are disclosed in candidate details.",
        "No PDF source is modified. A private temporary copy is removed after extraction; no text or path is sent over a network."};
    result.evidence = [worker_options = std::move(worker_options),
                       configured_root = std::move(private_data_root_path)](
        const diag::TableRescueSourceView& source, std::size_t maximum_candidates,
        std::size_t maximum_total_cells, std::stop_token cancellation)
        -> OperationResult<std::vector<diag::TableRescueCandidateEvidence>> {
        if (source.source_kind != diag::TableRescueSourceKind::pdf_document ||
            source.document_bytes.empty() ||
            source.document_bytes.size() > diag::kTableRescueHardMaximumInputBytes ||
            maximum_candidates == 0U || maximum_candidates > diag::kTableRescueHardMaximumCandidates ||
            maximum_total_cells == 0U || maximum_total_cells > diag::kTableRescueHardMaximumTotalCells) {
            return provider_error(OperationErrorCode::invalid_input,
                                  "PDF table extraction requires a bounded local PDF source and candidate limits.");
        }
        if (cancellation.stop_requested()) {
            return provider_error(OperationErrorCode::cancelled, "PDF table extraction was cancelled.");
        }

        auto root = private_data_root(configured_root);
        if (const auto* error = std::get_if<OperationError>(&root)) return *error;
        auto workspace_result = platform::PrivateTemporaryWorkspace::create(
            std::get<std::filesystem::path>(std::move(root)));
        if (const auto* error = std::get_if<OperationError>(&workspace_result)) return *error;
        auto workspace = std::get<platform::PrivateTemporaryWorkspace>(std::move(workspace_result));
        struct WorkspaceCleanup {
            platform::PrivateTemporaryWorkspace* value;
            ~WorkspaceCleanup() { if (value != nullptr) static_cast<void>(value->cleanup()); }
        } cleanup{&workspace};

        auto staged_path_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::pdf);
        if (const auto* error = std::get_if<OperationError>(&staged_path_result)) return *error;
        const auto staged_path = std::get<std::filesystem::path>(std::move(staged_path_result));
        const auto staged = write_private_pdf(staged_path, source.document_bytes, cancellation);
        if (const auto* error = std::get_if<OperationError>(&staged)) return *error;

        workers::PdfiumWorkerClient client(worker_options);
        auto document = client.inspect_document(staged_path, "table-rescue-pdf-inspect", cancellation);
        if (const auto* error = std::get_if<OperationError>(&document)) return *error;
        const auto& info = std::get<workers::PdfiumDocumentInfo>(document);
        if (info.input_bytes != source.document_bytes.size() || info.page_count == 0U ||
            info.page_count > kMaximumPdfPages || info.pages.size() != info.page_count) {
            return provider_error(OperationErrorCode::invalid_input,
                                  "PDFium's document summary did not match the bounded staged source.");
        }

        std::vector<diag::TableRescueCandidateEvidence> candidates;
        std::size_t total_cells = 0U;
        for (std::uint32_t page = 0U; page < info.page_count && candidates.size() < maximum_candidates; ++page) {
            if (cancellation.stop_requested()) {
                return provider_error(OperationErrorCode::cancelled, "PDF table extraction was cancelled.");
            }
            auto layout_result = client.extract_page_text_layout(
                staged_path, page, "table-rescue-pdf-layout-" + std::to_string(page), cancellation);
            if (const auto* error = std::get_if<OperationError>(&layout_result)) return *error;
            const auto& layout = std::get<PdfiumPageTextLayout>(layout_result);
            if (layout.input_bytes != info.input_bytes || layout.page_count != info.page_count ||
                layout.page_index != page ||
                std::abs(layout.page_width_points - info.pages[page].width_points) > 0.5 ||
                std::abs(layout.page_height_points - info.pages[page].height_points) > 0.5) {
                return provider_error(OperationErrorCode::invalid_input,
                                      "PDFium page geometry changed during the local extraction pass.");
            }
            const auto remaining_candidates = maximum_candidates - candidates.size();
            auto page_candidates = extract_page_candidates(
                layout, static_cast<std::size_t>(page) + 1U, source.source_reference,
                std::min(remaining_candidates, kMaximumCandidatesPerPage),
                maximum_total_cells, total_cells);
            if (const auto* error = std::get_if<OperationError>(&page_candidates)) return *error;
            auto values = std::get<std::vector<diag::TableRescueCandidateEvidence>>(std::move(page_candidates));
            candidates.insert(candidates.end(), std::make_move_iterator(values.begin()),
                              std::make_move_iterator(values.end()));
        }
        return candidates;
    };
    return result;
}

} // namespace nudglet::desktop
