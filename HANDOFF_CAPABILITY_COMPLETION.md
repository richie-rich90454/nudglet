# Handoff: Finish Every Capability in the 100-Tool Catalog

## Mission and source of truth

Complete every capability and product behavior in [FULL_PLAN.md](FULL_PLAN.md). Treat [IMPLEMENTATION_STATUS.md](IMPLEMENTATION_STATUS.md) as the live row-by-row ledger, and keep it accurate after every handoff. A capability is not done merely because it has a registry row, core function, CLI command, or desktop workspace. Check its full definition, write behavior, privacy and safety boundaries, authored coverage, documentation, and integration requirements in the plan.

## User's sequencing rule

The user explicitly requires all feature implementation to be authored and integrated before tests or similar checks are run. You may author test sources, fixtures, CTest registrations, documentation, and source-level coverage. **Do not configure, build, run tests, lint, format, benchmark, or perform execution-based verification until every tool implementation and project-wide implementation requirement is complete.** Keep verification statuses marked as pending; do not infer passing from authored test files.

## Start-of-task procedure

1. Read `FULL_PLAN.md` completely, then read all of `IMPLEMENTATION_STATUS.md`.
2. Check the live agent list and inspect the current worktree before taking ownership. The shared worktree contains substantial uncommitted work; never reset, clean, discard, or overwrite another lane's changes.
3. Select one bounded, independent capability lane. Assign feature-local source files to agents; the primary integrator owns `CMakeLists.txt`, `app/desktop/main.cpp`, `README.md`, the status ledger, and handoffs unless the owner explicitly transfers those files.
4. Read the existing core and CLI APIs and reuse the project's FLTK patterns. Do not add a placeholder UI or claim a stronger engine/format/security capability than the code provides.
5. Author implementation, meaningful test/fixture sources, CMake/CTest registration (through the primary integrator), documentation, and explicit unsupported-case reporting. Hand off exact paths, behaviors, limits, integration needs, and residual gaps.

## Current parallel lanes snapshot

Check live agent status; this snapshot can become stale.

- #87 Video Frame Contact Sheet & Extractor: native UI and the FFmpeg selected-file-only protocol restriction are integrated; remote-backed mounted paths remain indistinguishable and verification is deferred.
- #66 HAR Privacy Sanitizer: native UI integrated with cancellable local review, paged paths, hidden-by-default source preview, and verified no-overwrite export; authored checks remain unexecuted.
- #67 HAR Timeline Explorer: native UI integrated with bounded local loading, paged chronology and summary, and separate opt-ins for source/query values; authored checks remain unexecuted.
- #69 DNS & TLS Diagnoser: native UI integrated with fresh per-run disclosure/consent, cancellation, and privacy-gated DNS/TLS report fields; focused coverage and verification remain pending.
- #59 Binary & Hex Inspector: native workspace integrated with bounded paged hex/ASCII inspection, byte-range comparison, cancellation, and an in-memory extraction preview. No save path is exposed; UI coverage and execution checks remain deferred.
- #61 Link Rescue: four-mode native workspace integrated for offline URL cleanup, canonical extraction, component decode, and separate consent-gated cancellable short-link resolution; UI coverage and deferred verification remain.
- #58 Build Log Root-Cause Extractor: native workspace integrated for bounded local-file or pasted-text analysis, paged heuristic findings, cancellation, privacy-safe source labels, and visible truncation; UI coverage and deferred verification remain.
- #62 Redirect Chain Auditor: bounded explicit-consent hop-by-hop checks and cancellable paged native UI are integrated; fresh modal consent is required for each network run and URL identities are hidden by default; UI coverage and deferred verification remain.
- #81 Audio Transcriber: provider-neutral core, optional local Whisper.cpp adapter, and dedicated native transcription UI are integrated; speaker separation and UI coverage remain open.
- Image capabilities #21, #22, #24–28, and #30 have integrated native workspaces. #23 and #29 still need dedicated native workspaces. Keep the unresolved format, privacy, profile, decoder, and verification limits visible; see [HANDOFF_IMAGE_CAPABILITY_WAVE.md](HANDOFF_IMAGE_CAPABILITY_WAVE.md).
- #56/#57 Dependency SBOM and SQL workspace file readers are undergoing feature-local no-follow/path hardening.
- Root integration lane: #52 Log Timeline Correlator, #54 Git Patch Inspector, #57 SQL Schema Diff, and #60 Release Artifact Preflight workspaces authored and integrated; #56 SBOM and #53 Stack Trace workspaces are also integrated. Continue with the remaining catalog, system work, and shared integration.
- #73 Archive Inspector, #74 Archive Safety Preflight, #88 Media Metadata Privacy Cleaner, #89 Corrupt Media Triage, and #91 Local Network Drop now have native workspaces integrated in the desktop target/dashboard.
- #99 Workflow Composer is integrated with the five current CLI adapters. #100 Batch Action Queue is integrated with seven current CLI adapters; neither has full catalog-wide adapter coverage yet.

## Required completion audit for each capability

For each row in `IMPLEMENTATION_STATUS.md`, reconcile the plan against the actual source and answer all of these before marking it complete:

- Does the core implement the requested behavior with bounded inputs, memory, work, and output, and useful typed failures/cancellation?
- Does the CLI expose the required inputs and explicit choices without invoking a shell or silently changing source files?
- Is there a dedicated native workflow where required, with reviewable findings/previews, accessible controls, clear local/network/consent behavior, cancellation, and truthful coverage?
- Are outputs written only to explicit destinations, protected against symlink/reparse/path traversal/collision risks, never silently replacing existing data, and checked after persistence when applicable?
- Are authored core, CLI workflow, fixture, and UI/source coverage cases registered? Do they cover success, malformed input, limits, cancellation, no-overwrite, privacy, and partial coverage as appropriate?
- Are documentation, examples, dependency notices, and catalog search descriptors current?
- Are all unsupported formats, parser/engine gaps, uncertain results, and verification status visible in the UI and docs?

## Known cross-capability gaps to keep open

These examples are not the full backlog; the status ledger is authoritative and every remaining row must be reconciled.

- Several visual/PDF capabilities still lack native review workflows or built-in PDF rendering, OCR, writing, or independent verification engines (see #1 and #4–17).
- Several core/CLI tools still lack dedicated UI or workflow coverage, including many tools in #21–70; preserve the specific limits already recorded instead of marking these complete from core-only work.
- Archive Safety Preflight (#74) is integrated but needs its final source/coverage review when implementation work is done. Archive Inspector (#73) has authored core and CLI workflow coverage; verification is still deferred.
- #87 desktop integration and core-level external-reference rejection are complete; FFmpeg regression sources cover local sibling and loopback references, while remote-backed mounted filesystems remain an OS-level limitation. #88 and #89 have no desktop-specific test harnesses; existing core tests remain distinct from UI coverage.
- #91 has no live camera scan or automatic host-address discovery. #92 has its native consent/review UI, but inbound channel provisioning and clipboard/task-result sources remain.
- #65 local/remote review, #68 offline HTTP evidence review, and #92 handoff review workspaces are integrated; all require later UI/source-specific verification and keep their stated limits visible.
- #70 now has a native URL/query comparison and edit-preview workspace plus authored core/CLI privacy workflow coverage; UI-specific coverage and deferred verification remain. #64 now has local multi-file/pasted-text review and explicit format-to-clipboard export; UI-specific coverage and deferred verification remain. #90's native evidence-entry and correction-review workspace is integrated; it remains an evidence-only workflow without automatic extraction or matching.
- #99 has only five adapters; #100 has only seven and lacks live in-page progress. Add adapters only when their corresponding core/CLI actions are real and safe.
- Exact duplicate, archive, submission, email, and media workflows may need further output persistence verification and path/reparse review. Do not claim checks until they have actually run after the gate opens.

## Handoff format

For every lane, return:

1. Files authored or edited.
2. Behavior implemented and plan items covered.
3. Bounds, privacy/consent rules, cancellation and output-safety decisions.
4. Test/fixture sources written and CMake integration needed; explicitly state that none were run.
5. Remaining unsupported cases and next owner.

Keep the execution gate closed until all 100 capabilities and the system-wide requirements in [HANDOFF_SYSTEM_REQUIREMENTS.md](HANDOFF_SYSTEM_REQUIREMENTS.md) are implemented and integrated.
