# Handoff: Complete Nudglet Implementation

## Objective

Continue the user's request to implement Nudglet fully, with no omitted capabilities or requirements. The authoritative product specification is [FULL_PLAN.md](FULL_PLAN.md); read it completely before making implementation decisions. Use [IMPLEMENTATION_STATUS.md](IMPLEMENTATION_STATUS.md) as the current capability-by-capability ledger and update it as work lands. This handoff records execution constraints and current coordination only; it does not replace either source document.

## User constraints

- Finish the full implementation, including all 100 capabilities and the application-wide requirements, without substituting placeholders for real behavior.
- Write implementation and authored test sources first. Do **not** configure, build, run tests, lint, format, or otherwise verify until all requested tool implementations are complete.
- Work in parallel on independent capabilities when helpful. Preserve quality and completeness while doing so.
- Keep all user files safe; preserve the shared worktree and its existing edits. Do not reset, clean, or discard changes.
- Use American English and the required C++20 / FLTK / CMake / CLI11 stack. Follow all technology restrictions in `FULL_PLAN.md`.

## Current project state

The repository already contains substantial core, CLI, and native desktop implementations across the capability catalog. Many are still explicitly in progress because broader processing engines, feature-specific coverage, output verification, documentation, or deferred validation are incomplete. The exact state is in `IMPLEMENTATION_STATUS.md`; do not infer completion from a working core, CLI, or workspace alone. Supplemental handoffs split PDF/document work, remaining catalog work, and system/release requirements into [HANDOFF_PDF_DOCUMENT_COMPLETION.md](HANDOFF_PDF_DOCUMENT_COMPLETION.md), [HANDOFF_REMAINING_CAPABILITIES.md](HANDOFF_REMAINING_CAPABILITIES.md), and [HANDOFF_SYSTEM_RELEASE_COMPLETION.md](HANDOFF_SYSTEM_RELEASE_COMPLETION.md).

The shared workspace is actively edited by the primary agent and parallel agents. Recent changes are source-only; no configure, build, tests, lint, format, or verification have been run.

- The code-reader agent completed capability #2's QR/barcode builder source updates, authored #78 Near-Duplicate Document Finder coverage and a local-only FLTK workspace, and authored #51 Secret Scanner's dedicated review workspace. #78 and #51 desktop sources and #78's CTest workflow are integrated; neither capability has been verified.
- Capabilities #31–33, #51, #55, #75–78, #82, #3, and #98 now have dedicated FLTK workspace source integrated into the desktop target and dashboard tabs. All remain in progress, with exact limits in `IMPLEMENTATION_STATUS.md`.
- The primary agent added #3's crop canvas, asynchronous decode/analysis, editable cell/header review, bounded export preview, and exclusive no-overwrite save workflow, plus a PNG fixture helper and CLI workflow test source. These have not been run.
- Drive Preflight (#75) checks selected target metadata, bounds traversal, reports incomplete coverage, and now has a cancellable paged desktop review. Richer ACL/filesystem-feature inspection remains open.
- Filename Portability (#76) has read-only target-aware normalization/collision preview, paged native review, and registered core/CLI workflow source. It never applies suggested renames.
- Text diagnostics (#31–33) and Configuration File Doctor (#55) have local-only native workspaces; #55's supported parsers and remaining format limitations are recorded in the status ledger.
- The Secret Scanner (#51) remains heuristic, with a dedicated paged desktop review UI that shows redacted snippets only. #92 has native consent/review and receipt handling, but inbound channel provisioning plus automatic task-result/clipboard discovery remain.
- Quick Capture Shelf (#98) now has a session-only desktop workflow for drag-and-drop, pickers, URLs, text, direct dashboard-result capture, explicit retention, expiry, remove, and copy. It stores text in memory and file path references only, then clears on app exit.
- #77 Exact Duplicate Finder and #82 Subtitle Synchronizer now have dedicated native workflows, focused authored coverage, CTest workflow registration, and dashboard/CMake integration. Timing suggestions for #82 still require caller-provided samples; no built-in media engine exists.
- Audio Silence & Gap Inspector (#84) now has an integrated native review workspace, paged findings, cancellation, trim preview, and explicit new-file export, plus authored trim coverage. Supported audio remains the core's bounded PCM/IEEE-float RIFF/WAVE subset.
- Verified File Splitter & Joiner (#79) now has a cancellable native split/join workflow, metadata-only manifest preview, authored CLI workflow source/registration, and dashboard integration. Full chunk and reconstructed hash verification is performed only by Join before output creation.
- Subtitle Encoding & Format Repair (#83) now has a cancellable native load/repair/review/export workflow and newly authored core and CLI workflow coverage. It strictly decodes selected encodings and writes only an explicit new output.
- Image workspaces #21, #22, and #24–28 and #30 are integrated; #23 and #29 still need native workspaces. #28 and #56/#57 use hardened bounded file-reading paths. Check live agent status before relying on this snapshot. #52–62 and #81 native workspaces are integrated; exact feature limits and remaining coverage are in the implementation ledger. #99 is integrated with five current adapters; its persistent template catalog and broader adapters remain open. #100 still lacks live progress updates in its own page and broader action adapters. See [HANDOFF_IMAGE_CAPABILITY_WAVE.md](HANDOFF_IMAGE_CAPABILITY_WAVE.md) for image-lane ownership and caveats.
- Many other capabilities still have only core/CLI paths or partial engines. Reconcile all 100 rows and project-wide requirements against `FULL_PLAN.md`; do not treat this integration batch as completion.

Check the active agent list before assigning work. Respect each agent's current file ownership and integrate only after its handoff.

## Newly integrated worker IPC layer

The repository now has a bounded version-1 worker protocol codec, a cross-platform child-process exchange, a hello/request encoder, strict response-sequence validation, and a platform adapter that executes one-shot workers. Source and test registration are in `CMakeLists.txt`; read the current file and implementation status before changing those registrations. This is only a foundation: worker-family executables, operation routing, restricted temporary workspaces, output verification, and platform sandbox policies remain outstanding.

## How to continue

1. Read all of `FULL_PLAN.md`, then review `IMPLEMENTATION_STATUS.md` and the in-progress diff.
2. Check current agent ownership and shared-file boundaries. Continue with independent feature-local work while agents finish.
3. Finish every capability's meaningful behavior, validation/failure paths, CLI and native UI integration where specified, privacy and no-overwrite behavior, documentation, and authored tests. Add source/test/workflow registrations, but do not execute them yet.
4. Keep the status ledger precise and explicitly list unsupported cases; never claim unimplemented functionality.
5. Reconcile the entire catalog and all project-wide requirements against `FULL_PLAN.md`. Only after all tool implementations are complete may the test/build/validation phase start.

## Suggested skills

- `implement` for bounded feature work against the specification.
- `security-review` for file, network, credential, IPC, and output-handling changes.
- `requesting-code-review` and `code-review` after implementation is complete.
- Relevant language or framework skills listed in the Codex workspace catalog for the code being changed.
