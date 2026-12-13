# Handoff: Full-Catalog Integration and Deferred Validation

## Goal

Complete the entire native Nudglet product as specified by [FULL_PLAN.md](FULL_PLAN.md). Track each capability in [IMPLEMENTATION_STATUS.md](IMPLEMENTATION_STATUS.md); this handoff describes the final integration gate and must not be treated as evidence that the work is complete.

## Before validation is allowed

The user asked to finish all tool implementations first and specifically instructed the agent not to run tests or similar checks until then. Keep validation deferred until all of the following are implemented and registered:

1. All 100 capabilities have substantive behavior, input validation, bounded resource use, clear failure handling, and accurate limits.
2. Required command-line and native desktop workflows are integrated. A generic launcher or catalog entry does not count as a tool-specific workspace where the specification requires one.
3. Write paths preserve originals, use explicit destinations, prevent accidental overwrite, and verify persisted output where applicable.
4. Privacy, consent, cancellation, symlink/reparse-point behavior, network boundaries, and temporary-file cleanup meet the relevant requirements.
5. Each tool has meaningful authored core/CLI/UI coverage and test registration, plus documentation and examples required by the plan.
6. Worker families, operation routing, lazy engine loading, restricted workspaces, and honest platform sandbox claims satisfy the system architecture requirements.
7. Project-wide requirements are addressed: dependency/license notices, CI for Windows/macOS/Linux, packaging, configuration/persistence, accessibility and consistent native UX, and measured performance budgets (report measurements only after they are actually taken).

After the full implementation batch is complete, reconcile these conditions against `FULL_PLAN.md` and the status ledger. Then begin the verification phase: configure the supported build, resolve compile and integration issues, run the registered automated tests, inspect output behavior, and perform platform/package checks. Update statuses only from actual evidence; never call an authored-but-unexecuted test passing.

## Existing work that needs final integration attention

The worktree contains many added/modified sources and authored tests. Read the complete status ledger and inspect the diff before changing code. In particular, several capabilities have excellent core coverage but still explicitly lack desktop review workspaces, built-in document/media engines, broad format support, workflow adapters, CI, or package/license audit. Keep those gaps visible and work through them rather than declaring completion prematurely.

Worker IPC currently has bounded framing, direct child process exchange, cancellation/deadlines, response validation, and test-source registration. Full worker executables and resource/security isolation remain outstanding. Cross-device handoff now has an integrated receiver consent loop that stages one approved payload at a time and sends authenticated receipts after commit; native channel provisioning and desktop integration remain outstanding.

The latest source-only integration also adds dedicated native workspaces for image capabilities #21, #22, #23, and #24–30. #21 offers redacted paged JPEG/PNG/WebP privacy review, cleanup previews, UTC PNG timestamp correction, and exclusive new-file export with exact read-back; #22 adds cancellable watermark preview and full-render-before-write batch export using staged byte verification, exclusive publication, and identity-checked rollback with residual-path reporting; #23 adds hand-drawn masks, explicit permission confirmation, before/after review, and verified no-overwrite output; #24 keeps metadata values hidden by default and does not claim C2PA verification; #25 supports only explicit raw RGB24 matrix/TRC profile transforms and does not preserve profiles/alpha/metadata; #26 provides heuristic alpha repair previews and new PNG export without ICC or source metadata preservation; #27 combines bounded metadata-only scans with direct FFmpeg runtime inventory without promising conversion; #28 provides read-only paged GIF/APNG/WebP findings and frame details with no-follow bounded reads and partial decode caveats; #29 provides a JPEG-only review-first batch correction flow with explicit time inputs, preflight, reversible records, and verified output; #30 keeps DPI as separately entered metadata and offers no subjective print-quality prediction. #5 and #6 also now have native batch-review and photo-rectification workspaces; #5 PDF export is in progress. Remaining format/engine gaps, authored UI coverage, and deferred validation remain open. See [HANDOFF_IMAGE_CAPABILITY_WAVE.md](HANDOFF_IMAGE_CAPABILITY_WAVE.md) for current ownership and limitations. The rest of this paragraph continues to describe the already integrated #3, #31–33, #51, #55, #72–74, #75–80, #82–86, #88–89, #91, and #93–100 workspaces and their previously recorded caveats. These are not verified or complete: keep the execution gate closed until all capability and project-wide implementation work is authored and integrated.

Recent source-only additions include the Engine Manager metadata/planning/lazy-activation API with focused authored coverage, a concrete local archive store in progress, and an optional Tesseract worker/client with local language discovery and bounded OCR-page mapping. The vcpkg `local-ocr` feature and matching configure/build/test presets keep language data independent. Searchable PDF integration still needs the PoDoFo writer, worker orchestration, independent output verification, CLI, and native workflow. Native #4 guided live capture is connected through Windows GDI, macOS CoreGraphics, and local-X11 providers to explicit capture/finish/cancel controls, window hiding/restoration, and in-memory frame transfer. It captures full-display frames on one display per session, stops at 32 frames, and cannot interrupt a native capture call; Windows requires an interactive Default desktop, macOS requires Screen Recording permission, and Linux Wayland portal/PipeWire remains unavailable. #4 provider coverage source is registered; desktop coverage remains pending. #5 Scan Batch Deskewer exports raster-only PDF and PPM previews, with focused PDF and CLI workflow coverage authored and registered. #20 PDF Submission Preflight has an integrated native editable profile and in-app readiness/findings/pages/images report; PDF/A conformance, cryptographic signature verification, and automatic effective-DPI inference remain unsupported. Source coverage was authored or updated without execution. Keep the no-checks gate closed until every capability and system-level implementation is authored and integrated.

Capability #14 PDF Structure Doctor is also integrated as a bounded local review workspace with sanitized findings and coverage, opt-in candidate generation, explicit rewrite acknowledgment, and exclusive byte-verified output. It does not claim a complete ISO 32000 audit and cannot preserve signatures across a rewrite.

## Suggested skills

- `implement` for remaining capability implementation.
- `security-review` for final privacy, data-flow, process, archive, and network audits.
- `requesting-code-review` followed by `code-review` before treating the implementation batch as ready.
- `webapp-testing` only if testing a permitted web-based support surface; the application UI itself must remain native as specified.
