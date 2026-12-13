# Nudglet Full Implementation Handoff

**Handoff date:** 2026-12-13  
**Purpose:** Resume the user's full implementation request in this shared repository. This handoff is a starting map, not a completion claim.

## Mission

Complete all 100 Nudglet capabilities and every project-wide requirement in [`FULL_PLAN.md`](FULL_PLAN.md), with no omitted behavior, placeholder implementations, or unregistered integrations. Keep [`IMPLEMENTATION_STATUS.md`](IMPLEMENTATION_STATUS.md) accurate as source is authored. Do not call the project complete while any required feature or shared system requirement remains incomplete.

## User's execution rules

- Finish source implementation for every tool and all required shared systems before running tests or other checks. During this source phase, do not configure, build, run tests, lint, format, debug, benchmark, or perform the final audit. Test and fixture **sources** may be authored and registered.
- Only after all feature and system source is complete, reconcile it against the full plan and tracker; then begin the audit and verification stages in [`HANDOFF_FINAL_INTEGRATION.md`](HANDOFF_FINAL_INTEGRATION.md).
- Preserve quality and completeness while making prompt progress. Parallel agents are authorized for independent feature slices. Assign explicit file ownership, avoid shared-file overlap, and integrate results before changing another agent's files.
- Commit as work progresses, with one file per detailed commit. Never stage the whole worktree. Preserve every existing user/agent edit; do not reset, clean, or discard changes.

These instructions are more recent and specific than any older handoff that suggests running checks earlier. Historical test/build notes in the status tracker describe earlier snapshots and do not verify the current source tree or open the current execution gate.

## Read these sources before implementation

1. Read all of [`FULL_PLAN.md`](FULL_PLAN.md). It is the authoritative specification for the catalog and cross-cutting requirements.
2. Read all of [`IMPLEMENTATION_STATUS.md`](IMPLEMENTATION_STATUS.md). It is the live per-capability ledger; all rows remain in progress until their stated definition of done is met.
3. Read [`HANDOFF_SYSTEM_REQUIREMENTS.md`](HANDOFF_SYSTEM_REQUIREMENTS.md) and [`HANDOFF_FINAL_INTEGRATION.md`](HANDOFF_FINAL_INTEGRATION.md) for shared-system gaps and the deferred validation gate.
4. Read the relevant focused handoffs before touching those areas: [`HANDOFF_PDF_DOCUMENT_COMPLETION.md`](HANDOFF_PDF_DOCUMENT_COMPLETION.md), [`HANDOFF_REMAINING_CAPABILITIES.md`](HANDOFF_REMAINING_CAPABILITIES.md), [`HANDOFF_SYSTEM_RELEASE_COMPLETION.md`](HANDOFF_SYSTEM_RELEASE_COMPLETION.md), [`HANDOFF_IMAGE_CAPABILITY_WAVE.md`](HANDOFF_IMAGE_CAPABILITY_WAVE.md), [`HANDOFF_PARALLEL_WORKSTREAMS.md`](HANDOFF_PARALLEL_WORKSTREAMS.md), [`HANDOFF_CAPABILITY_COMPLETION.md`](HANDOFF_CAPABILITY_COMPLETION.md), and [`HANDOFF_28_ANIMATED_IMAGE_INTEGRITY.md`](HANDOFF_28_ANIMATED_IMAGE_INTEGRITY.md).
5. Read [`ENGINE_CATALOG_FORMAT.md`](ENGINE_CATALOG_FORMAT.md) before changing engine catalog, signing, or trust behavior.

If older handoffs disagree with the plan, tracker, current source, or the user's latest instructions, follow the plan and latest user instructions, then update the tracker and this handoff when the conflict affects continuation.

## Current state and recent source work

The repository has substantial core, CLI, desktop, worker, dependency, CI, packaging, and documentation source already authored. This does **not** mean all tools or system requirements are complete. The shared worktree contains a large in-progress change set, including untracked files. Inspect current ownership and status before editing; never discard files because Git reports them as untracked.

Recent completed source lanes include:

- **#3 Screen-to-Table:** managed installed OCR pack selection is integrated with Engine Manager, including explicit selection/use, language discovery through the worker, and an activation lease while OCR uses the pack. Managed packs require `<installed engine root>/tessdata/*.traineddata`; manual local tessdata selection remains available.
- **#12 Keep This Page Sharp:** exact per-image JPEG quality choices are applied only to inspected, supported candidates; desktop choices are bound to the inspected PDF SHA-256 and are not silently substituted. The documented proxy is `(integer FFmpeg qscale - 2) / 29`, range 20–95, and is not a perceptual quality score. Arbitrary measured `fit-plan` candidates remain estimates because they have no verified image bytes to apply. See [`docs/KEEP_THIS_PAGE_SHARP.md`](docs/KEEP_THIS_PAGE_SHARP.md).
- **#13 Table Rescue:** installed OCR packs are listed and activated only after explicit user choice; actual languages are discovered by the OCR worker and the lease remains alive for the provider. Desktop Engine Manager wiring is in [`app/desktop/main.cpp`](app/desktop/main.cpp). The focused test source is registered in `CMakeLists.txt`.
- **#27 HEIF/AVIF:** bounded, brand-gated first-frame decode and runtime availability reporting are authored for the core, CLI, and desktop, with focused source coverage and documentation. Decoder support depends on the linked FFmpeg build; brand recognition alone is not reported as successful decode.
- **#78 Near-Duplicate Document Finder:** mixed PDFs preserve embedded text and use explicitly configured local OCR only for text-empty pages, with bounded rendering and coverage reporting.

The Table Rescue lane was committed one file at a time in commits `151f0a4`, `c52f399`, `a563b7d`, `0f0f1af`, and `3632b01`. Those commits contain source, focused coverage, desktop wiring, and tracker updates. This records authored work only; no tests or builds were run for that lane.

The #12 PDF-quality lane was committed one file at a time in `f3381e0`, `281cc8f`, `a6bfd1e`, `11f64cb`, `68041ed`, `c428bdb`, `edc0792`, and `d25a1ed`. It includes the backend API/implementation, CLI and desktop integration, focused authored coverage, and guide. These commits record source only; no tests or builds were run. Other in-progress source may touch shared files such as `app/cli/main.cpp`, `CMakeLists.txt`, `app/desktop/main.cpp`, and the capability registry; assign a single integration owner for those files.

## Work still required

Use the plan and ledger to enumerate exact missing requirements; do not infer completeness from the number of source files or dashboard entries. In particular, reconcile and finish:

- substantive behavior, bounds, input validation, failure paths, cancellation, privacy disclosures, supported formats, and output-safety requirements for every capability;
- complete CLI and feature-specific native desktop integrations where required, plus authored/registered focused coverage, examples, and accurate user documentation;
- worker-family executables and lifecycle/error/progress/deadline handling, operation routing, isolated temporary workspaces, output verification, and honest platform isolation claims;
- optional local engines and their consumer wiring, license/notice closure, and unavailable/partial-coverage behavior;
- build and dependency source across supported platforms, CI, install/uninstall, package contents, signing/release source, and complete dependency/license inventory/SBOM handling;
- native keyboard/accessibility/high-DPI/resizing and consistent result/progress/error UX, privacy-safe history/configuration, and first-run disclosures;
- lazy loading, worker-pool/resource limits, and authored budget controls. Measure performance only after the source gate opens; never represent estimates as measurements;
- the remaining documentation and supported-format matrices listed in the plan and tracker.

The exact active gaps change as implementation lands. Keep each tracker row specific about implemented behavior and unsupported cases, but retain its in-progress status until the complete definition of done is authored and later verified.

## Continuation procedure

1. Check the live agent roster and current Git status. Respect active file ownership and preserve every pre-existing change.
2. Work through missing capabilities in independent, bounded slices. Delegate only non-overlapping files; reserve central CMake, registry, CLI dispatch, and desktop shell edits for an integration owner.
3. For each slice, implement the real behavior and its bounds, privacy and failure cases; author focused test/fixture sources, register them, update docs, and update the corresponding tracker row. Do not execute the tests yet.
4. Commit each file separately with a specific message. Before each commit, confirm the index is clear, stage exactly one named path, verify it is the only staged path, commit, then confirm the index is clear again. Never use `git add -A` or `git commit -a` in this shared worktree.
5. Keep the source gate closed until all 100 capabilities and all shared requirements are implemented and registered. Then perform the full plan-to-source audit, open the verification phase, resolve compile/integration failures, run registered tests, inspect relevant UI and outputs, and complete the platform, security, licensing, package, and measurement work described by the plan.
6. Report completion only from observed results. Separate authored source, executed checks, and unresolved limitations clearly.

## Suggested skills

- `implement` for source work against the full plan.
- `full-output-enforcement` when generating large complete implementations or supporting source.
- `security-review` for file, archive, network, secret, process, IPC, and output-handling work after the relevant implementation is authored.
- `requesting-code-review` and `code-review` after the full implementation batch is ready for review.
- Use the relevant C++, CMake, frontend, document, or platform skill when its technology is directly involved. Do not use testing or review skills to run checks before the user's source-completion gate opens.
