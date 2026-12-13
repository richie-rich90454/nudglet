# Handoff: PDF and Document Capability Completion

## Objective

Complete the PDF/document work in [FULL_PLAN.md](FULL_PLAN.md) against the definitions of done in [IMPLEMENTATION_STATUS.md](IMPLEMENTATION_STATUS.md). Do not mark a capability complete until its core behavior, safe failure handling, CLI and desktop integration, output verification where applicable, authored coverage, and user documentation are all present.

## Sequencing gate

The user explicitly requires every tool implementation to be written before any verification. Until the entire capability and system source batch is complete, do not run CMake configure, dependency installation, build, test, lint, format, static-analysis, or other validation commands. Test source and workflow registration may be authored and integrated without execution.

## Current PDF dependency constraints

The default manifest does not provide PDFium, Tesseract, or Noto Sans. A pinned, separately source-built PDFium SDK workflow and isolated PDFium worker/client are authored. An optional vcpkg `local-ocr` feature and Tesseract worker/client are authored; language data stays separate and is never downloaded automatically. Searchable PDF Maker now has the PoDoFo 1.1.3 writer worker, concrete local orchestration, independent PDFium verification of structure/text/geometry/rendered pages, exact persisted-byte readback, CLI workflow, and a dedicated native workspace source. Test sources exercise a local fake-provider success path, cancellation, visual-verification failure, no-overwrite behavior, and privacy-safe metadata. CMake sources and test targets are registered; dashboard instantiation in `app/desktop/main.cpp`, final third-party notice closure, and all deferred verification remain. Keep provider-absence and explicit unsupported states honest; do not claim the real PDFium/Tesseract/PoDoFo packages or language models are available unless selected and installed.

## Capability scope and remaining work

Re-read the corresponding sections in `FULL_PLAN.md` and exact status details before editing. The principal open work includes:

- **#1–10:** #1 PDF worker integration is being authored to route rendered pages into the existing QR/barcode pipeline. #4 now includes guided live capture with Windows GDI, macOS CoreGraphics, and local-X11 providers connected to capture/finish/cancel controls; sessions use full-display frames, one display, 32-frame maximum, and cannot interrupt an active native capture call. Windows requires an interactive Default desktop, macOS requires Screen Recording permission, Linux Wayland portal/PipeWire remains unsupported; desktop-specific coverage and deferred verification remain. #5 now includes a shared-encoder raster-only PDF path alongside PPM, with focused PDF and CLI workflow sources registered; PDF output is not searchable, and active decode/final publication are not cancellable. Remaining scope includes PDF-based extraction for additional image/document capabilities, OCR-capable code reading, #6 automatic corner/curvature correction and additional image encoders, semantic/structural PDF comparison, and recursive traversal/review. #2 QR/barcode and #3 Screen-to-Table already have substantial source implementations; inspect status before reopening them.
- **#11–20:** Searchable PDF Maker source work now includes the isolated PoDoFo writer, PDFium/Tesseract/PoDoFo orchestration, independent PDFium structure/text/geometry/render verification, exact published-byte readback, CLI workflow, native FLTK workspace source, and focused authored workflow tests. Core, desktop, fixture, and test source registration is present in CMake; the parent integrator still owns dashboard instantiation in `app/desktop/main.cpp`. Complete optional dependency notice closure and deferred verification while preserving the no-checks gate. Also finish Upload Doctor, Keep Page Sharp, Table Rescue, PDF Structure, True PDF Redaction, PDF geometry normalization, font/glyph auditing, form/annotation integrity review, and Submission Package Preflight according to each feature's full definition. Existing parser, CLI, and workspace coverage varies; preserve the limitations recorded in the status ledger.
- **Cross-cutting:** add bounded local rendering/OCR providers and their dependencies, report unavailable engines clearly, preserve originals, use exclusive no-overwrite destinations, and verify persisted output bytes when writing derived files.

## Ownership and integration

Before editing, inspect `git status`, `IMPLEMENTATION_STATUS.md`, CMake source registration, current dashboard includes/instances, and live agent assignments. The worktree is shared and already contains broad uncommitted implementation changes; do not reset, clean, replace, or discard them. Keep isolated feature work in new files where practical. The primary integrator owns shared CMake, dashboard, README, and status changes unless a file owner explicitly hands them off.

## Completion record

For each capability, record the actual engine/provider, supported formats, bounds, cancellation and failure behavior, writes and output verification, coverage source, authored tests/workflows, UI state, and known platform limitations. Mark it in progress until all required work is complete. Preserve the user's no-verification gate in every future handoff.
