# Handoff: Image Capability Wave (#21–30)

## Objective and execution gate

Complete image capabilities #21–30 against [FULL_PLAN.md](FULL_PLAN.md), reconcile every feature with [IMPLEMENTATION_STATUS.md](IMPLEMENTATION_STATUS.md), and preserve all current work. The user explicitly requires all tool implementation work to be authored and integrated before any tests or comparable verification run. Test sources and registrations may be written, but do not configure, build, run tests, lint, format, or execute verification until every capability and system requirement is implemented.

## Current ownership snapshot

Check live agent status before touching feature-local files. Root owns shared CMake, dashboard registration, README/status updates, and final integration.

| Capability | Current state | Next action |
|---|---|---|
| #21 Image Metadata & Privacy Auditor | Bounded no-follow JPEG/PNG/WebP metadata core, CLI, and redacted native paged workspace are integrated. It supports selective cleanup previews, UTC PNG timestamp correction, WebP chunk removal with RIFF size/VP8X metadata-flag updates, and atomic no-overwrite export with exact read-back. A WebP CLI workflow source and WebP core coverage are authored; execution remains deferred. | Keep values redacted by default. Compressed PNG text and extended XMP remain opaque; TIFF/GIF/HEIF/AVIF are unsupported; WebP image payloads are not decoded. POSIX publication uses same-directory hard links and may fail on unsupported filesystems. |
| #22 Watermark Studio | Bounded core/CLI and native workspace are integrated, with up to 100 explicitly selected sources, cancellable preview, and full-render-before-write PNG/raster-PDF export. A shared writer stages and byte-verifies all artifacts, then publishes with exclusive no-overwrite semantics and identity-checked rollback; residual paths are reported. Focused core and CLI workflow sources are authored and the CLI workflow is registered. | Keep printable-ASCII font, input decoder limits, raster-PDF output, and deferred verification visible. |
| #23 Authorized Visible Watermark Cleanup | Bounded reconstruction core/CLI and a permission-confirmed, review-first native mask/preview/export workspace with exclusive verified output are integrated. | Preserve explicit authorization, transparent APNG/pixel-dependent metadata caveats, and deferred verification. |
| #24 AI Provenance Inspector | Core, CLI and cancellable native paged review are integrated. Metadata values are redacted by default. | Keep C2PA discovery distinct from cryptographic verification; no desktop verifier is configured. |
| #25 Image Color Profile Doctor | Core, CLI, and native inspection/raw RGB24 conversion review are integrated. New output is exclusive and read-back verified. | Preserve explicit limits: no embedded profile extraction/container inspection, only RGB matrix/TRC v2/v4 with XYZ PCS, no LUT/color-managed transform, alpha, or metadata preservation. |
| #26 Alpha Edge & Halo Repair | Core, CLI, and native controls/previews/export workspace are integrated. | Keep heuristic findings and source profile/metadata loss visible; output must remain a verified new PNG. |
| #27 Image Format Compatibility Doctor | Core, CLI, runtime FFmpeg probe logic, and native paged findings workspace are integrated. CLI and desktop request bounded in-memory first-frame decoding for JPEG/PNG/WebP/TIFF/GIF and report decode availability/failure and dimension agreement. | Preserve unknown HEIF/AVIF support, first-frame-only animation/multi-page TIFF coverage, no SVG evaluation, full HEIF/AVIF property parsing, missing desktop-specific coverage, and deferred verification. |
| #28 Animated Image Integrity Doctor | Bounded parser, FFmpeg in-memory decode report, CLI, and native paged read-only findings/frame review are integrated. The core file reader opens bounded ordinary files using no-follow OS handles and verifies the opened bytes. | Keep incomplete parser/decode coverage visible; do not call decode coverage a visual-quality judgment. POSIX remote-mounted filesystems cannot be classified reliably. |
| #29 EXIF Timestamp & Timezone Corrector | Reversible JPEG/TIFF/PNG eXIf/WebP EXIF batch core, content-detected CLI extensions, registry, authored core/CLI coverage, and a review-first native multi-format correction workspace with source hashes, explicit timezone/DST/drift controls, per-image preview, batch preflight, cancellation, and verified persistence are integrated. Desktop test coverage is authored and registered for correction settings, preview invalidation, and gated empty-queue actions; it cannot drive file-picker image review, cancellation, or publication. | Preserve unsupported HEIF/AVIF, XMP/GPS-only dates, missing-tag insertion, no regional timezone inference, and deferred verification. |
| #30 Image Print-Size Preflight | Core, CLI, and native cancellable workspace are integrated. | DPI remains caller-entered metadata; animated images use the first frame; no resampling or subjective print-quality estimate is provided. POSIX remote mounts cannot be classified reliably. |

## Shared integration conventions

- FLTK workspaces live in `app/desktop/` and call core APIs without moving algorithms into the UI.
- Use explicit file selection, bounded local reads, cancellation for substantial work, and hidden-by-default paths/metadata values.
- Any write requires an explicit new destination, no-overwrite semantics, source preservation, and persistence verification where applicable.
- Keep supported format/decoder gaps, partial scans, heuristics, profile loss, and OS-specific network-mount caveats visible in both UI and documentation.
- Do not modify a feature-local source while its agent lane is active. Integrate only after the owner reports completion.
- Check current CMake/dashboard registration before adding sources or instances; avoid duplicate registrations.
- Add meaningful coverage sources/registrations as implementation proceeds, but do not execute any checks until the global gate is opened by completing the entire catalog and system requirements.

## Remaining requirements beyond these ten tools

This wave is not project completion. The remaining catalog capabilities, native workflows, worker families/routing/sandboxing, built-in document/OCR engines, dependency/license notices, cross-platform CI, package/signing work, performance measurements, and documentation reconciliation remain governed by [HANDOFF_REMAINING_CAPABILITIES.md](HANDOFF_REMAINING_CAPABILITIES.md), [HANDOFF_SYSTEM_REQUIREMENTS.md](HANDOFF_SYSTEM_REQUIREMENTS.md), and [HANDOFF_FINAL_INTEGRATION.md](HANDOFF_FINAL_INTEGRATION.md). Do not mark a capability complete merely because a workspace was integrated or authored test source exists.
