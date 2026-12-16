// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_target_size_optimizer.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kMaximumImageAssetsPerPage = kPdfTargetOptimizerMaximumAssets;

struct AssetReference {
    std::size_t page_index{};
    const PdfImageOptimizationAsset* asset{};
    std::size_t original_option_index{std::numeric_limits<std::size_t>::max()};
    std::size_t selected_option_index{std::numeric_limits<std::size_t>::max()};
};

struct CandidateMove {
    std::size_t reference_index{};
    std::size_t option_index{};
    std::size_t bytes_saved{};
    double quality_cost_delta{};
    double cost_per_byte{};
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "PDF target-size planning was cancelled."};
}

[[nodiscard]] bool valid_identifier(std::string_view id) noexcept {
    if (id.empty() || id.size() > kPdfTargetOptimizerMaximumIdentifierBytes) {
        return false;
    }
    for (const char character : id) {
        const auto byte = static_cast<unsigned char>(character);
        const bool valid = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
                           (byte >= '0' && byte <= '9') || byte == '_' || byte == '-' || byte == '.';
        if (!valid) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool add_bounded(std::size_t& total, std::size_t value, std::size_t maximum) noexcept {
    if (value > maximum - total) {
        return false;
    }
    total += value;
    return true;
}

[[nodiscard]] bool valid_options(const PdfTargetOptimizerOptions& options) noexcept {
    return options.maximum_pages > 0U && options.maximum_pages <= kPdfTargetOptimizerMaximumPages &&
           options.maximum_assets > 0U && options.maximum_assets <= kPdfTargetOptimizerMaximumAssets &&
           options.maximum_options > 0U && options.maximum_options <= kPdfTargetOptimizerMaximumOptions;
}

[[nodiscard]] bool same_selection(const PdfImageOptionSelection& left,
                                  const PdfImageOptionSelection& right) noexcept {
    return left.page_number == right.page_number && left.asset_id == right.asset_id &&
           left.option_id == right.option_id && left.original_bytes == right.original_bytes &&
           left.planned_bytes == right.planned_bytes && left.quality_loss == right.quality_loss &&
           left.protected_image == right.protected_image && left.changes_content == right.changes_content;
}

[[nodiscard]] bool same_page_comparison(const PdfPageSizeComparison& left,
                                        const PdfPageSizeComparison& right) noexcept {
    return left.page_number == right.page_number && left.original_bytes == right.original_bytes &&
           left.planned_bytes == right.planned_bytes && left.fixed_non_image_bytes == right.fixed_non_image_bytes &&
           left.image_count == right.image_count && left.changed_image_count == right.changed_image_count &&
           left.protected_page == right.protected_page;
}

[[nodiscard]] bool matches_canonical_plan(const PdfTargetOptimizationReport& provided,
                                          const PdfTargetOptimizationReport& canonical) noexcept {
    if (provided.outcome != canonical.outcome || provided.source_pdf_bytes != canonical.source_pdf_bytes ||
        provided.target_bytes != canonical.target_bytes ||
        provided.minimum_achievable_bytes != canonical.minimum_achievable_bytes ||
        provided.estimated_output_bytes != canonical.estimated_output_bytes ||
        provided.estimated_bytes_saved != canonical.estimated_bytes_saved ||
        provided.total_quality_cost != canonical.total_quality_cost ||
        provided.changed_image_count != canonical.changed_image_count ||
        provided.uses_deterministic_greedy_selection != canonical.uses_deterministic_greedy_selection ||
        provided.vector_content_preserved_by_plan != canonical.vector_content_preserved_by_plan ||
        provided.font_content_preserved_by_plan != canonical.font_content_preserved_by_plan ||
        provided.whole_document_rasterization_suggested || provided.writer_evidence_supplied ||
        provided.pdf_change_confirmed || provided.compression_confirmed ||
        provided.pages.size() != canonical.pages.size() ||
        provided.image_selections.size() != canonical.image_selections.size()) {
        return false;
    }
    for (std::size_t index = 0U; index < provided.pages.size(); ++index) {
        if (!same_page_comparison(provided.pages[index], canonical.pages[index])) {
            return false;
        }
    }
    for (std::size_t index = 0U; index < provided.image_selections.size(); ++index) {
        if (!same_selection(provided.image_selections[index], canonical.image_selections[index])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool candidate_is_better(const CandidateMove& candidate, const CandidateMove& current,
                                       const std::vector<AssetReference>& references) noexcept {
    if (candidate.cost_per_byte != current.cost_per_byte) {
        return candidate.cost_per_byte < current.cost_per_byte;
    }
    if (candidate.bytes_saved != current.bytes_saved) {
        return candidate.bytes_saved > current.bytes_saved;
    }
    const auto& candidate_id = references[candidate.reference_index].asset->asset_id;
    const auto& current_id = references[current.reference_index].asset->asset_id;
    if (candidate_id != current_id) {
        return candidate_id < current_id;
    }
    const auto& candidate_option = references[candidate.reference_index]
                                       .asset->options[candidate.option_index].option_id;
    const auto& current_option = references[current.reference_index]
                                     .asset->options[current.option_index].option_id;
    return candidate_option < current_option;
}

} // namespace

OperationResult<PdfTargetOptimizationReport>
plan_pdf_target_size(const PdfTargetOptimizationInput& input,
                     const PdfTargetOptimizerOptions& options,
                     std::stop_token cancellation) {
    if (!valid_options(options) || input.source_pdf_bytes == 0U ||
        input.source_pdf_bytes > kPdfTargetOptimizerMaximumBytes || input.target_bytes == 0U ||
        input.target_bytes > kPdfTargetOptimizerMaximumBytes ||
        input.shared_fixed_bytes > input.source_pdf_bytes || input.pages.empty() ||
        input.pages.size() > options.maximum_pages || input.pages.size() > kPdfTargetOptimizerMaximumPages) {
        return invalid_input("PDF source, target, page facts, or planner limits exceed their supported bounds.");
    }

    std::size_t source_accounted_bytes = input.shared_fixed_bytes;
    std::size_t total_assets = 0U;
    std::size_t total_options = 0U;
    std::vector<AssetReference> references;
    std::vector<std::string> asset_ids;
    references.reserve(std::min(options.maximum_assets, kPdfTargetOptimizerMaximumAssets));
    asset_ids.reserve(references.capacity());

    for (std::size_t page_index = 0U; page_index < input.pages.size(); ++page_index) {
        if (cancellation.stop_requested()) {
            return cancelled();
        }
        const auto& page = input.pages[page_index];
        if (page.page_number != page_index + 1U || page.original_bytes == 0U ||
            page.fixed_non_image_bytes > page.original_bytes ||
            page.vector_content_bytes > page.fixed_non_image_bytes ||
            page.font_bytes > page.fixed_non_image_bytes - page.vector_content_bytes ||
            page.images.size() > kMaximumImageAssetsPerPage) {
            return invalid_input("PDF pages must be consecutive and have consistent fixed-content byte facts.");
        }
        if (!add_bounded(source_accounted_bytes, page.original_bytes, input.source_pdf_bytes)) {
            return invalid_input("Page byte totals exceed the original PDF byte count.");
        }
        std::size_t page_accounted_bytes = page.fixed_non_image_bytes;
        if (page.images.size() > options.maximum_assets - total_assets) {
            return invalid_input("PDF image asset count exceeds the configured limit.");
        }
        total_assets += page.images.size();
        if (total_assets > options.maximum_assets || total_assets > kPdfTargetOptimizerMaximumAssets) {
            return invalid_input("PDF image asset count exceeds the configured limit.");
        }
        for (const auto& asset : page.images) {
            if (cancellation.stop_requested()) {
                return cancelled();
            }
            if (!valid_identifier(asset.asset_id) || asset.original_bytes == 0U || asset.pixel_count == 0U ||
                asset.pixel_count > kPdfTargetOptimizerMaximumPixelsPerAsset) {
                return invalid_input("PDF image asset identifiers, original sizes, or pixel counts are invalid.");
            }
            if (std::find(asset_ids.begin(), asset_ids.end(), asset.asset_id) != asset_ids.end()) {
                return invalid_input("PDF image asset identifiers must be unique across the document.");
            }
            asset_ids.push_back(asset.asset_id);
            if (!add_bounded(page_accounted_bytes, asset.original_bytes, page.original_bytes)) {
                return invalid_input("Image stream byte totals exceed their page byte count.");
            }
            const bool protected_asset = page.protected_page || asset.protected_image;
            if (protected_asset) {
                if (!asset.options.empty()) {
                    return invalid_input("Protected pages and images cannot contain recompression candidates.");
                }
                references.push_back({page_index, &asset});
                continue;
            }
            if (asset.options.empty() || asset.options.size() > kPdfTargetOptimizerMaximumOptionsPerAsset) {
                return invalid_input("Each mutable image needs bounded compression options including its source.");
            }
            if (asset.options.size() > options.maximum_options - total_options) {
                return invalid_input("Combined PDF compression options exceed the configured limit.");
            }
            total_options += asset.options.size();
            if (total_options > kPdfTargetOptimizerMaximumOptions) {
                return invalid_input("Combined PDF compression options exceed the hard limit.");
            }
            std::size_t original_option_count = 0U;
            for (std::size_t option_index = 0U; option_index < asset.options.size(); ++option_index) {
                const auto& candidate = asset.options[option_index];
                if (!valid_identifier(candidate.option_id) || candidate.output_bytes == 0U ||
                    candidate.output_bytes > asset.original_bytes || !std::isfinite(candidate.quality_loss) ||
                    candidate.quality_loss < 0.0 || candidate.quality_loss > 1.0) {
                    return invalid_input("An image candidate has an invalid identifier, byte size, or quality cost.");
                }
                for (std::size_t prior = 0U; prior < option_index; ++prior) {
                    if (asset.options[prior].option_id == candidate.option_id) {
                        return invalid_input("Image candidate identifiers must be unique within an asset.");
                    }
                }
                if (candidate.changes_content) {
                    if (candidate.output_bytes >= asset.original_bytes) {
                        return invalid_input("Changed image candidates must be smaller than the original image.");
                    }
                } else {
                    ++original_option_count;
                    if (candidate.output_bytes != asset.original_bytes || candidate.quality_loss != 0.0) {
                        return invalid_input("An unchanged image option must preserve source bytes at zero quality cost.");
                    }
                }
            }
            if (original_option_count != 1U) {
                return invalid_input("Each mutable image must have exactly one unchanged source option.");
            }
            AssetReference reference;
            reference.page_index = page_index;
            reference.asset = &asset;
            for (std::size_t option_index = 0U; option_index < asset.options.size(); ++option_index) {
                if (!asset.options[option_index].changes_content) {
                    reference.original_option_index = option_index;
                    reference.selected_option_index = option_index;
                    break;
                }
            }
            references.push_back(reference);
        }
        if (page_accounted_bytes != page.original_bytes) {
            return invalid_input("Fixed page content plus image streams must equal the reported page byte count.");
        }
    }
    if (source_accounted_bytes != input.source_pdf_bytes) {
        return invalid_input("Shared fixed bytes plus page bytes must equal the reported source PDF size.");
    }
    if (total_assets > options.maximum_assets) {
        return invalid_input("PDF image asset count exceeds the configured limit.");
    }
    std::sort(references.begin(), references.end(), [](const auto& left, const auto& right) {
        return left.asset->asset_id < right.asset->asset_id;
    });

    std::size_t minimum_bytes = input.shared_fixed_bytes;
    for (const auto& page : input.pages) {
        if (!add_bounded(minimum_bytes, page.fixed_non_image_bytes, input.source_pdf_bytes)) {
            return invalid_input("Fixed PDF content exceeds the source byte count.");
        }
    }
    for (auto& reference : references) {
        const auto& asset = *reference.asset;
        if (asset.protected_image || input.pages[reference.page_index].protected_page) {
            if (!add_bounded(minimum_bytes, asset.original_bytes, input.source_pdf_bytes)) {
                return invalid_input("Protected PDF content exceeds the source byte count.");
            }
            continue;
        }
        auto smallest = std::min_element(asset.options.begin(), asset.options.end(), [](const auto& left, const auto& right) {
            if (left.output_bytes != right.output_bytes) {
                return left.output_bytes < right.output_bytes;
            }
            if (left.quality_loss != right.quality_loss) {
                return left.quality_loss < right.quality_loss;
            }
            return left.option_id < right.option_id;
        });
        if (!add_bounded(minimum_bytes, smallest->output_bytes, input.source_pdf_bytes)) {
            return invalid_input("Minimum candidate PDF size exceeds the source byte count.");
        }
    }

    std::size_t estimated_bytes = input.source_pdf_bytes;
    while (estimated_bytes > input.target_bytes) {
        if (cancellation.stop_requested()) {
            return cancelled();
        }
        std::optional<CandidateMove> best_move;
        for (std::size_t reference_index = 0U; reference_index < references.size(); ++reference_index) {
            const auto& reference = references[reference_index];
            if (reference.selected_option_index == std::numeric_limits<std::size_t>::max()) {
                continue;
            }
            const auto& asset = *reference.asset;
            const auto& current = asset.options[reference.selected_option_index];
            for (std::size_t option_index = 0U; option_index < asset.options.size(); ++option_index) {
                const auto& candidate = asset.options[option_index];
                if (candidate.output_bytes >= current.output_bytes) {
                    continue;
                }
                const auto saved = current.output_bytes - candidate.output_bytes;
                const auto cost_delta = (candidate.quality_loss - current.quality_loss) *
                                        static_cast<double>(asset.pixel_count);
                CandidateMove move{reference_index, option_index, saved, cost_delta,
                                   cost_delta / static_cast<double>(saved)};
                if (!best_move || candidate_is_better(move, *best_move, references)) {
                    best_move = move;
                }
            }
        }
        if (!best_move) {
            break;
        }
        auto& reference = references[best_move->reference_index];
        reference.selected_option_index = best_move->option_index;
        estimated_bytes -= best_move->bytes_saved;
    }

    PdfTargetOptimizationReport report;
    report.outcome = minimum_bytes <= input.target_bytes ? PdfTargetOptimizationOutcome::target_feasible
                                                         : PdfTargetOptimizationOutcome::target_infeasible;
    report.source_pdf_bytes = input.source_pdf_bytes;
    report.target_bytes = input.target_bytes;
    report.minimum_achievable_bytes = minimum_bytes;
    report.estimated_output_bytes = estimated_bytes;
    report.estimated_bytes_saved = input.source_pdf_bytes - estimated_bytes;
    report.whole_document_rasterization_suggested = false;
    report.pages.reserve(input.pages.size());
    report.image_selections.reserve(references.size());
    std::vector<std::size_t> page_planned_bytes(input.pages.size());
    std::vector<std::size_t> page_changed_images(input.pages.size(), 0U);
    std::vector<std::size_t> page_image_counts(input.pages.size(), 0U);
    for (std::size_t page_index = 0U; page_index < input.pages.size(); ++page_index) {
        page_planned_bytes[page_index] = input.pages[page_index].fixed_non_image_bytes;
    }
    long double total_quality_cost = 0.0L;
    for (const auto& reference : references) {
        const auto& asset = *reference.asset;
        const auto& page = input.pages[reference.page_index];
        PdfImageOptionSelection selection;
        selection.page_number = page.page_number;
        selection.asset_id = asset.asset_id;
        selection.original_bytes = asset.original_bytes;
        selection.protected_image = asset.protected_image || page.protected_page;
        ++page_image_counts[reference.page_index];
        const auto selected_index = reference.selected_option_index;
        if (selected_index == std::numeric_limits<std::size_t>::max()) {
            selection.planned_bytes = asset.original_bytes;
        } else {
            const auto& candidate = asset.options[selected_index];
            selection.option_id = candidate.option_id;
            selection.planned_bytes = candidate.output_bytes;
            selection.quality_loss = candidate.quality_loss;
            selection.changes_content = candidate.changes_content;
            total_quality_cost += static_cast<long double>(candidate.quality_loss) * asset.pixel_count;
        }
        if (selection.changes_content) {
            ++report.changed_image_count;
            ++page_changed_images[reference.page_index];
        }
        if (!add_bounded(page_planned_bytes[reference.page_index], selection.planned_bytes,
                         input.pages[reference.page_index].original_bytes)) {
            return invalid_input("Selected page image sizes exceed the source page size.");
        }
        report.image_selections.push_back(std::move(selection));
    }
    report.total_quality_cost = static_cast<double>(total_quality_cost);
    if (!std::isfinite(report.total_quality_cost)) {
        return invalid_input("Combined image quality cost exceeds the supported numeric range.");
    }
    for (std::size_t page_index = 0U; page_index < input.pages.size(); ++page_index) {
        const auto& page = input.pages[page_index];
        report.pages.push_back({page.page_number, page.original_bytes, page_planned_bytes[page_index],
                                page.fixed_non_image_bytes, page_image_counts[page_index],
                                page_changed_images[page_index], page.protected_page});
    }
    return report;
}

OperationResult<PdfTargetSizeVerification>
verify_pdf_target_size_output(const PdfTargetOptimizationInput& input,
                              const PdfTargetOptimizationReport& plan,
                              const PdfOptimizationWriterEvidence& writer_evidence,
                              const PdfTargetOptimizerOptions& options,
                              std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return cancelled();
    }
    auto canonical_result = plan_pdf_target_size(input, options, cancellation);
    if (const auto* error = std::get_if<OperationError>(&canonical_result)) {
        return *error;
    }
    const auto& canonical = std::get<PdfTargetOptimizationReport>(canonical_result);
    if (!matches_canonical_plan(plan, canonical)) {
        return invalid_input("Writer evidence must be verified against an unmodified planner result.");
    }
    if (writer_evidence.final_pdf_bytes &&
        (*writer_evidence.final_pdf_bytes == 0U ||
         *writer_evidence.final_pdf_bytes > kPdfTargetOptimizerMaximumBytes)) {
        return invalid_input("Writer-reported PDF byte count is outside the supported bounds.");
    }

    PdfTargetSizeVerification verification;
    const bool exact_size_available = writer_evidence.write_completed &&
                                      writer_evidence.exact_final_byte_count_measured &&
                                      writer_evidence.final_pdf_bytes.has_value();
    const bool all_preservation_attested = writer_evidence.protected_pages_preserved &&
                                           writer_evidence.protected_images_preserved &&
                                           writer_evidence.vector_content_preserved &&
                                           writer_evidence.font_content_preserved;
    verification.writer_evidence_complete = exact_size_available && writer_evidence.selected_plan_applied &&
                                            all_preservation_attested;
    verification.plan_application_confirmed = writer_evidence.write_completed &&
                                              writer_evidence.selected_plan_applied;
    verification.protected_content_confirmed = writer_evidence.write_completed &&
                                               writer_evidence.protected_pages_preserved &&
                                               writer_evidence.protected_images_preserved;
    verification.vector_content_confirmed = writer_evidence.write_completed &&
                                            writer_evidence.vector_content_preserved;
    verification.font_content_confirmed = writer_evidence.write_completed &&
                                          writer_evidence.font_content_preserved;
    if (exact_size_available) {
        verification.exact_final_pdf_bytes = writer_evidence.final_pdf_bytes;
        verification.estimated_size_matches_exact_size =
            *writer_evidence.final_pdf_bytes == plan.estimated_output_bytes;
        verification.target_met = *writer_evidence.final_pdf_bytes <= plan.target_bytes;
    }
    // A writer output that misses the requested target is discarded by the caller, so no change or
    // compression claim is confirmed for it even when the plan was applied and content was preserved.
    verification.pdf_change_confirmed = verification.writer_evidence_complete &&
                                        verification.target_met.value_or(false) &&
                                        plan.changed_image_count > 0U;
    verification.compression_confirmed = verification.pdf_change_confirmed &&
                                         *writer_evidence.final_pdf_bytes < input.source_pdf_bytes;

    if (!exact_size_available) {
        verification.status = PdfWriterVerificationStatus::writer_evidence_incomplete;
    } else if (*writer_evidence.final_pdf_bytes > plan.target_bytes) {
        verification.status = PdfWriterVerificationStatus::target_missed;
    } else if (verification.writer_evidence_complete) {
        verification.status = PdfWriterVerificationStatus::target_met_preserved;
    } else {
        verification.status = PdfWriterVerificationStatus::target_met_preservation_unconfirmed;
    }
    return verification;
}

std::string_view to_string(PdfTargetOptimizationOutcome outcome) noexcept {
    switch (outcome) {
    case PdfTargetOptimizationOutcome::target_feasible:
        return "target_feasible";
    case PdfTargetOptimizationOutcome::target_infeasible:
        return "target_infeasible";
    }
    return "unknown";
}

std::string_view to_string(PdfWriterVerificationStatus status) noexcept {
    switch (status) {
    case PdfWriterVerificationStatus::writer_evidence_incomplete:
        return "writer_evidence_incomplete";
    case PdfWriterVerificationStatus::target_met_preservation_unconfirmed:
        return "target_met_preservation_unconfirmed";
    case PdfWriterVerificationStatus::target_met_preserved:
        return "target_met_preserved";
    case PdfWriterVerificationStatus::target_missed:
        return "target_missed";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
