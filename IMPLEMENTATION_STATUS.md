# Nudglet Implementation Status

This tracker records verified implementation state against `FULL_PLAN.md`. A capability is not complete until its behavior, validation, failure handling, tests, UI and CLI integration, output verification, and documentation meet the definition of done.

## Current milestone

**Initial capability implementations (in progress).** The C++20 core and CLI build locally; the lightweight 100-entry capability registry and shared operation model are in place, alongside active core and CLI implementations for File Identity & Signature Doctor, Cross-Platform Drive Preflight, Unicode Detective, Text Cleanup, deterministic Natural Rewrite analysis, Terminology Consistency Auditor, Text Compare & Merge, local plus explicitly confirmed remote checks for Citation & DOI Auditor, conservative preview-based Markdown Repair & Linter, the offline Markdown Asset & Link Auditor, preview-based Email Thread Cleaner, text-only Secret Scrubber, and preview-based CSV Repair. These remain in progress until their desktop UI and remaining specification requirements are complete.

## Environment and foundation

| Requirement | Status | Evidence / next step |
|---|---|---|
| Repository inspection and preservation | Complete | Clean `main` branch at initial inspection; existing `FULL_PLAN.md`, `LICENSE`, and `.gitignore` preserved. |
| C++20 compiler | Tested | GCC 16.2 compiled the core, CLI, and tests. Clang 23 is available; MSVC `cl.exe` was not found. |
| CMake and Ninja | Tested | CMake 4.4.2 configured and built the project with Ninja 1.13.2. |
| vcpkg manifest tooling | In progress | Added a pinned registry baseline and repository-local bootstrap scripts; vcpkg was not available locally, so the manifest build has not been run. |
| FLTK 1.4.5 and FLUID | Not started | Neither FLTK nor FLUID was found through the current package lookup. |
| Core library and capability registry | In progress | `nudglet_core` contains 100 lightweight capability descriptors and a shared request, planning, artifact, progress, cancellation, and preview model. Three file diagnostics plus Text Cleanup, deterministic Natural Rewrite analysis, Terminology Consistency Auditor, Text Compare & Merge, local plus opt-in network Citation & DOI checks, Markdown linting and repair previews, a bounded local Markdown asset/link audit, conservative email-thread cleanup previews, a bounded UTF-8 text secret-scrubbing preview, and bounded CSV diagnostics with review-only row candidates have active partial implementations; native DOCX/PDF redaction and remaining processing behavior are not implemented. |
| Shared operation, validation, cancellation, and result model | In progress | Added typed operation errors and a stop-token cancellation seam used by directory preflight and text comparison; planning, progress, artifacts, and output verification remain. |
| CLI11 command-line application | In progress | Shared-core commands provide human-readable and JSON output for file identification, portability checks, Unicode analysis, text cleanup, email-thread cleanup, secret-scrubbing, and CSV repair previews, Natural Rewrite analysis, terminology and citation audits, Markdown repair previews, the offline `docs audit-links` project scan, and word/sentence/paragraph comparison and merge previews. Markdown, email-thread, secret-scrubber, and CSV changes remain preview-only; the secret scrubber accepts UTF-8 text, not native document files, and JSON findings omit matched text. DOI resolution and URL checks require explicit flags plus a confirmation flag, use bounded HTTP(S) requests, and reject nonpublic socket destinations. Glossary schemas reject unsupported and duplicate fields; batch input and shell completion remain outstanding. |
| FLTK desktop shell | Not started | Build after FLTK is available; keep processing logic in the shared core. |
| Worker process and versioned IPC | Not started | Add worker lifecycle, bounded messages, cancellation, and cleanup. |
| Temporary artifact handling | Not started | Use randomized application-specific paths and preserve originals. |
| Automated tests and CTest | In progress | Catch2 tests cover the three file diagnostics, Text Cleanup, Email Thread Cleaner category detection and preservation, Secret Scrubber detection, preview preservation, deterministic findings, UTF-8/resource validation, custom patterns and cancellation, CSV quoting, embedded newlines, delimiter detection, row counts, headers, BOM and encoding checks, preview-only suggestions, bounds, and cancellation, deterministic Natural Rewrite analysis, Terminology Consistency Auditor, Text Compare & Merge, local Citation & DOI checks, Markdown repair and lint findings, Markdown asset/link resolution including multiline links/tags, Unicode reference labels and long unmatched delimiters, anchors, code/comment exclusions, case mismatches, duplicate and unused references, invalid UTF-8, resource limits, truncation accuracy and cancellation, registry uniqueness/search, and shared operation metadata; one case-collision test is skipped because the local filesystem is case-insensitive. CLI integration tests cover glossary schema validation, compare/merge, citation audit plus network-consent workflows, Markdown preview/source-preservation workflows, clean/failing Markdown project audits, email cleanup, secret-scrubber previews, and CSV row previews/source preservation. Cross-platform and broader capability coverage remain. |
| CI and packaging foundation | Not started | Add Windows, macOS, and Linux build paths after local build is established. |
| Security, privacy, and license inventory | Not started | Maintain accurate records; make no unsupported compliance claims. |
| Memory and performance measurements | Not started | Measure release builds; do not report estimates as measurements. |
| Required repository documentation | In progress | Added README, CONTRIBUTING, SECURITY, and a preliminary dependency notice. ICU and libcurl are recorded for Unicode analysis and explicit network checks; exact resolved dependency versions and release notices remain to be audited. |

## Capability catalog

Statuses use the vocabulary from the implementation directive. Names and scope below mirror the authoritative catalog. A capability stays in progress until its full behavior, validation, tests, UI and CLI integration, output verification, and documentation are complete.

### A. Screen, scanning, and visual extraction

| # | Capability | Status |
|---:|---|---|
| 1 | Universal Code Reader | Not started |
| 2 | QR & Barcode Payload Builder | Not started |
| 3 | Screen-to-Table Extractor | Not started |
| 4 | Scrolling Capture Stitcher | Not started |
| 5 | Scan Batch Deskewer | Not started |
| 6 | Document Photo Rectifier | Not started |
| 7 | Share Check | Not started |
| 8 | Redaction Verifier | Not started |
| 9 | Visual Difference & Alignment | Not started |
| 10 | Visual Duplicate Clusterer | Not started |

### B. PDF and document diagnostics

| # | Capability | Status |
|---:|---|---|
| 11 | Upload Doctor | Not started |
| 12 | Keep This Page Sharp | Not started |
| 13 | Table Rescue | Not started |
| 14 | PDF Structure Doctor | Not started |
| 15 | Searchable PDF Maker | Not started |
| 16 | True PDF Redaction | Not started |
| 17 | PDF Geometry Normalizer | Not started |
| 18 | PDF Font & Glyph Auditor | Not started |
| 19 | PDF Form & Annotation Integrity Doctor | Not started |
| 20 | PDF Submission Preflight | Not started |

### C. Image integrity, metadata, and watermarks

| # | Capability | Status |
|---:|---|---|
| 21 | Image Metadata & Privacy Auditor | Not started |
| 22 | Watermark Studio | Not started |
| 23 | Authorized Visible Watermark Cleanup | Not started |
| 24 | AI Provenance Inspector | Not started |
| 25 | Image Color Profile Doctor | Not started |
| 26 | Alpha Edge & Halo Repair | Not started |
| 27 | Image Format Compatibility Doctor | Not started |
| 28 | Animated Image Integrity Doctor | Not started |
| 29 | EXIF Timestamp & Timezone Corrector | Not started |
| 30 | Image Print-Size Preflight | Not started |

### D. Text, writing, and document content

| # | Capability | Status |
|---:|---|---|
| 31 | Unicode Detective | In progress |
| 32 | Text Cleanup | In progress |
| 33 | Natural Rewrite / AI Humanizer | In progress |
| 34 | Terminology Consistency Auditor | In progress |
| 35 | Text Compare & Merge | In progress |
| 36 | Citation & DOI Auditor | In progress |
| 37 | Markdown Repair & Linter | In progress |
| 38 | Markdown Asset & Link Auditor | In progress |
| 39 | Email Thread Cleaner | In progress |
| 40 | Text & Document Secret Scrubber | In progress |

### E. Structured data and developer utilities

| # | Capability | Status |
|---:|---|---|
| 41 | Structured Data Workbench | In progress |
| 42 | CSV Repair | In progress |
| 43 | CSV Locale & Type Normalizer | In progress |
| 44 | JSONL / NDJSON Repair | Not started |
| 45 | JSON Schema Inference & Validator | Not started |
| 46 | Regex Workbench | Not started |
| 47 | Encoding & Line Ending Doctor | Not started |
| 48 | JWT / JWS Inspector | Not started |
| 49 | PEM & Certificate Bundle Inspector | Not started |
| 50 | OpenAPI Contract Diff | Not started |

### F. Project diagnostics and engineering workflows

| # | Capability | Status |
|---:|---|---|
| 51 | Secret Scanner | Not started |
| 52 | Log Timeline Correlator | Not started |
| 53 | Stack Trace Organizer | Not started |
| 54 | Git Patch & Conflict Inspector | Not started |
| 55 | Configuration File Doctor | Not started |
| 56 | Dependency License & SBOM Auditor | Not started |
| 57 | SQL Schema & Migration Diff | Not started |
| 58 | Build Log Root-Cause Extractor | Not started |
| 59 | Binary & Hex Inspector | Not started |
| 60 | Release Artifact Preflight | Not started |

### G. Links, web diagnostics, and network content

| # | Capability | Status |
|---:|---|---|
| 61 | Link Rescue | Not started |
| 62 | Redirect Chain Auditor | Not started |
| 63 | Domain Homograph Inspector | Not started |
| 64 | Batch Link Extractor & Deduplicator | Not started |
| 65 | Broken Link Checker | Not started |
| 66 | HAR Privacy Sanitizer | Not started |
| 67 | HAR Timeline Explorer | Not started |
| 68 | HTTP Response Diagnoser | Not started |
| 69 | DNS & TLS Diagnoser | Not started |
| 70 | URL Query Inspector & Diff | Not started |

### H. Files, archives, and cross-platform compatibility

| # | Capability | Status |
|---:|---|---|
| 71 | File Identity & Signature Doctor | In progress |
| 72 | File & Folder Content Diff | Not started |
| 73 | Archive Inspector | Not started |
| 74 | Archive Safety Preflight | Not started |
| 75 | Cross-Platform Drive Preflight | In progress |
| 76 | Filename Portability & Collision Resolver | Not started |
| 77 | Exact Duplicate Finder | Not started |
| 78 | Near-Duplicate Document Finder | Not started |
| 79 | Verified File Splitter & Joiner | Not started |
| 80 | Folder Snapshot & Manifest | Not started |

### I. Media and specialized content diagnostics

| # | Capability | Status |
|---:|---|---|
| 81 | Audio Transcriber | Not started |
| 82 | Subtitle Synchronizer | Not started |
| 83 | Subtitle Encoding & Format Repair | Not started |
| 84 | Audio Silence & Gap Inspector | Not started |
| 85 | Loudness & Clipping Auditor | Not started |
| 86 | Media Compatibility Doctor | Not started |
| 87 | Video Frame Contact Sheet & Extractor | Not started |
| 88 | Media Metadata Privacy Cleaner | Not started |
| 89 | Corrupt Media Triage | Not started |
| 90 | Audio/Video Synchronization Diagnoser | Not started |

### J. Transfer, personal data, and workflows

| # | Capability | Status |
|---:|---|---|
| 91 | Local Network Drop | Not started |
| 92 | Cross-Device Handoff | Not started |
| 93 | VCF Contact Repair & Deduplicator | Not started |
| 94 | ICS Calendar Repair & Deduplicator | Not started |
| 95 | Email Archive Attachment Extractor | Not started |
| 96 | Email Authentication Header Analyzer | Not started |
| 97 | Submission Package Validator | Not started |
| 98 | Quick Capture Shelf | Not started |
| 99 | Workflow Composer | Not started |
| 100 | Batch Action Queue | Not started |

## Immediate next tasks

1. Continue implementing real behaviors for the remaining capabilities in the shared core and CLI, beginning with the Phase 1 text, file, and link workflows. A catalog entry stays in progress until its required UI and validation are also complete.
2. Integrate the implemented operations into the specified FLTK 1.4.5 desktop shell after the first functional coverage of the full catalog is in place.
3. Resolve the pinned vcpkg manifest build, finish the dependency and license inventory, and add Windows, macOS, and Linux CI without changing global toolchains.
