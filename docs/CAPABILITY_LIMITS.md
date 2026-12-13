# Capability Limits

This file records the limits and unsupported cases that each capability explicitly documents. All 100 capabilities are currently `in_progress`, so every entry describes an advertised contract rather than a verified build.

Evidence codes:

- **R**: capability registry descriptor (`core/src/capabilities/capability_registry.cpp`).
- **D**: a capability document under `docs/` or its CLI/usage text.
- **T**: the implementation tracker (`IMPLEMENTATION_STATUS.md`).

A capability with no listed limit may still have undocumented limits. Bounds are engineering limits, not measured performance.

## A. Screen, scanning, and visual extraction

| # | Capability | Documented limits and unsupported cases | Evidence |
| ---: | --- | --- | --- |
| 1 | Universal Code Reader | PDF input requires the installed PDFium helper. Decoded URLs are never opened automatically. Batch and payload output are bounded. | R, T |
| 2 | QR & Barcode Payload Builder | Only QR, Code 128, EAN-13, and UPC-A are generated. SVG output is payload-free. | R, T |
| 3 | Screen-to-Table Extractor | OCR needs a separately installed Tesseract language pack. OCR quality and boundary detection vary. | R, T |
| 4 | Scrolling Capture Stitcher | A session stops at 32 frames and stays on one display. An active native capture call cannot be interrupted. PDF output is a page-slice plan. Wayland capture needs a D-Bus/PipeWire portal provider; Windows needs an interactive desktop; macOS needs Screen Recording permission. | T |
| 5 | Scan Batch Deskewer | PDF export is raster-only. Active image decoding is not interruptible. | T |
| 6 | Document Photo Rectifier | Arbitrary page-surface dewarping is not implemented. Edge-sag correction is bounded to 15% of estimated page height. | T |
| 7 | Share Check | Face counting needs a user-selected OpenCV cascade and an isolated worker. Absent models, skipped surfaces, and over-limit surfaces are reported as incomplete. Invisible, clipped, or occluded PDF text classification and some attachment contents remain incomplete. | T |
| 8 | Redaction Verifier | Binary attachments, unsupported encodings, and off-page, clipped, occluded, or optional-content text classes remain incomplete. Unreferenced evidence keeps coverage partial. A no-match result does not prove redaction. | R, T |
| 9 | Visual Difference & Alignment | Reports pixel evidence, not semantic or structural equivalence. Embedded PDF text may include invisible or out-of-crop content. | R, T |
| 10 | Visual Duplicate Clusterer | Similarity is heuristic and uncertainty-labelled. Clusters are built only from likely candidate links. | R, T |

## B. PDF and document diagnostics

| # | Capability | Documented limits and unsupported cases | Evidence |
| ---: | --- | --- | --- |
| 11 | Upload Doctor | Only extension-copy corrections are produced, and only for recognized signature/extension pairs. Other conversion or correction actions are unsupported. Ambiguity is disclosed. | D, T |
| 12 | Keep This Page Sharp | Local PDF input is capped at 128 MiB, 512 pages, 250,000 objects, and 8,192 image resources. Only standalone 8-bit DeviceRGB JPEG streams are recompressed. The facts planner is estimate-only. Encrypted, signed, annotated, interactive-form, and parse-warning PDFs are rejected by the writer. | D |
| 13 | Table Rescue | Scanned-page OCR needs local Tesseract. OCR quality varies. | T |
| 14 | PDF Structure Doctor | Not a complete ISO 32000 audit. PDF rewrites do not preserve signatures. | T |
| 15 | Searchable PDF Maker | The OCR provider is optional. Third-party notice closure is pending. Unsupported provider cases fail closed. | R, T |
| 16 | True PDF Redaction | Encrypted-source preview and image-target OCR are unavailable. Signatures may be invalidated. Unsafe cases fail closed. | T |
| 17 | PDF Geometry Normalizer | Rejects encrypted, signed, annotated, AcroForm, tagged, and page-relative-structure PDFs, plus parse warnings. Does not render pages and does not claim ISO 32000 conformance. | D |
| 18 | PDF Font & Glyph Auditor | Glyph coverage and text extraction are explicitly unavailable. | R, T |
| 19 | PDF Form & Annotation Integrity Doctor | Does not render or refresh appearances, execute actions, or verify external link destinations. Field values and action payloads are omitted. | R, T |
| 20 | PDF Submission Preflight | Does not check PDF/A conformance or cryptographic signature validity. Effective image DPI needs complete image-placement evidence. | R, T |

## C. Image integrity, metadata, and watermarks

| # | Capability | Documented limits and unsupported cases | Evidence |
| ---: | --- | --- | --- |
| 21 | Image Metadata & Privacy Auditor | BigTIFF, GIF, HEIF, AVIF, and non-XMP compressed text are unsupported. TIFF evidence conflicts between the doc and tracker. Block-level removal can discard unrelated metadata. Metadata values are never displayed in findings. | D, T |
| 22 | Watermark Studio | Output is raster PNG or a single-page raster PDF. The built-in font is printable ASCII. | R, T |
| 23 | Authorized Visible Watermark Cleanup | CLI requires an 8-bit PNG and an exact-size P2/P5 grayscale mask. Pixel-dependent and APNG metadata are dropped. User authority must be confirmed. | D, R |
| 24 | AI Provenance Inspector | No full C2PA manifest, signature, signer-trust, revocation, or image-content-binding verifier is configured. GUID MD5 does not authenticate metadata. Status is reported as unverified or unsupported. | R, D, T |
| 25 | Image Color Profile Doctor | Full ICC conformance and LUT or color-managed conversion are pending. Raster conversion does not preserve image-container metadata. Profile extraction creates a new profile file only. | R, T |
| 26 | Alpha Edge & Halo Repair | ICC profile and other source metadata are not preserved in the repaired PNG. Findings are heuristic. | R, T |
| 27 | Image Format Compatibility Doctor | HEIF/AVIF facts are limited to primary-item properties. Unknown essential properties and ambiguous associations remain incomplete. Decode attempts cover only the first frame and may be unavailable. | R, T |
| 28 | Animated Image Integrity Doctor | POSIX network mounts cannot be reliably distinguished from local files. Frame-decode coverage depends on FFmpeg. | T |
| 29 | EXIF Timestamp & Timezone Corrector | HEIF/AVIF, XMP or GPS-only timestamps, automatic regional/DST inference, and missing-tag insertion are unsupported. The registry advertises JPEG only, while the tracker reports TIFF, PNG eXIf, and WebP EXIF parsing. | R, T |
| 30 | Image Print-Size Preflight | Opens no image file and modifies no pixels. DPI metadata is caller-entered. It makes no resampling-quality claim. | R |

## D. Text, writing, and document content

The registry declares Windows only for this category.

| # | Capability | Documented limits and unsupported cases | Evidence |
| ---: | --- | --- | --- |
| 31 | Unicode Detective | Only UTF-8 text is documented. Platform support is declared as Windows only. | R |
| 32 | Text Cleanup | Binary document parsing and rewriting are unsupported. | T |
| 33 | Natural Rewrite / AI Humanizer | The optional generative provider is not implemented. No AI-detector evasion is guaranteed. | R, T |
| 34 | Terminology Consistency Auditor | Abbreviation detection is an uppercase-ASCII heuristic. | T |
| 35 | Text Compare & Merge | UTF-8 text only. Granularity and diff limits are reported. | R, T |
| 36 | Citation & DOI Auditor | DOI resolution and URL reachability run only with explicit consent. | R, T |
| 37 | Markdown Repair & Linter | Front-matter and Markdown parsing are heuristic. | T |
| 38 | Markdown Asset & Link Auditor | Full Markdown dialect rendering is out of scope. Coverage can be incomplete under the shared reference cap. | T |
| 39 | Email Thread Cleaner | No MIME or HTML parsing, no `.eml` containers, no localized reply headers, and no arbitrary signature recognition. | D, T |
| 40 | Text & Document Secret Scrubber | Preview-only redaction. Detection is heuristic and matched values are not retained. | R, T |

## E. Structured data and developer utilities

The registry declares Windows only for this category.

| # | Capability | Documented limits and unsupported cases | Evidence |
| ---: | --- | --- | --- |
| 41 | Structured Data Workbench | NUL is rejected. Canonicalization is bounded and source comments are not preserved. | R, T |
| 42 | CSV Repair | UTF-8-only interpretation. POSIX mount classification is unreliable. | T |
| 43 | CSV Locale & Type Normalizer | UTF-8 delimited text only. No workbook parsing or metadata preservation. | T |
| 44 | JSONL / NDJSON Repair | UTF-8 only. Missing record contents are not inferred. Delimiter recovery is withheld when candidates are ambiguous. | T |
| 45 | JSON Schema Inference & Validator | Validates and infers only the supported Draft 2020-12 subset. | R, T |
| 46 | Regex Workbench | RE2-compatible syntax only. Matching, captures, and replacement previews are bounded. | R |
| 47 | Encoding & Line Ending Doctor | Input is capped at 1 MiB. Automatic legacy detection and mojibake repair are heuristic. | R, T |
| 48 | JWT / JWS Inspector | No signature verification or policy validation. Decoded values are hidden by default. | R, T |
| 49 | PEM & Certificate Bundle Inspector | No cryptographic key math, signature, trust, hostname, or revocation validation. Encrypted and OpenSSH formats, unknown PKCS#8 algorithms, and multi-prime RSA are unsupported. | R, T |
| 50 | OpenAPI Contract Diff | External references are not fetched and schemas are not fully evaluated. Compatibility is not proven for every consumer. | R, T |

## F. Project diagnostics and engineering workflows

| # | Capability | Documented limits and unsupported cases | Evidence |
| ---: | --- | --- | --- |
| 51 | Secret Scanner | Detection is heuristic. The scan is read-only. Skipped and truncated paths are reported. | R, T |
| 52 | Log Timeline Correlator | Missing timestamps are reported as incomplete input. Parsing is bounded. | R, T |
| 53 | Stack Trace Organizer | Parsing and redaction are heuristic. UI coverage is pending. | T |
| 54 | Git Patch & Conflict Inspector | Read-only dry run; it never writes files. | R, T |
| 55 | Configuration File Doctor | Supports only `.env`, INI, TOML, YAML, and JSON. Project inventory completeness is limited and disclosed. | R, T |
| 56 | Dependency License & SBOM Auditor | Export contains report values regardless of display concealment. Serializers are not interruptible mid-call. | T |
| 57 | SQL Schema & Migration Diff | Conservative SQLite and PostgreSQL parser subset. SQL is never executed. | R, T |
| 58 | Build Log Root-Cause Extractor | Heuristic. The registry declares no platform and marks metadata incomplete. | R |
| 59 | Binary & Hex Inspector | Views are bounded. Region extraction writes a new file only after a source recheck. | R, T |
| 60 | Release Artifact Preflight | Read-only. Signature and provenance checks are limited. | T |

## G. Links, web diagnostics, and network content

| # | Capability | Documented limits and unsupported cases | Evidence |
| ---: | --- | --- | --- |
| 61 | Link Rescue | Short-link resolution needs explicit consent and is one hop. Functional parameters are preserved only as modeled. | R, T |
| 62 | Redirect Chain Auditor | Blocks private and non-public targets. Requires explicit consent. | R, T |
| 63 | Domain Homograph Inspector | Heuristic. It never claims a domain is malicious without evidence. | R |
| 64 | Batch Link Extractor & Deduplicator | Extracts HTTP(S) URLs from text sources only. | R |
| 65 | Broken Link Checker | Remote checks require consent and report status categories, not guarantees. | R, T |
| 66 | HAR Privacy Sanitizer | HAR 1.2 only. Structure is preserved while sensitive values are redacted. | R |
| 67 | HAR Timeline Explorer | HAR 1.2 only. Transfer sizes are limited to HAR-reported fields. | R, T |
| 68 | HTTP Response Diagnoser | Offline diagnosis only; it never sends a request. Accepts HTTP/1.0 and HTTP/1.1 messages only. | R, T |
| 69 | DNS & TLS Diagnoser | Requires explicit network consent. Never connects to private or reserved addresses. Queries only A, AAAA, CNAME, MX, and TXT. | R, T |
| 70 | URL Query Inspector & Diff | Offline only. Sensitive values are redacted by default. | R, T |

## H. Files, archives, and cross-platform compatibility

| # | Capability | Documented limits and unsupported cases | Evidence |
| ---: | --- | --- | --- |
| 71 | File Identity & Signature Doctor | Covers only the advertised signature set. MIME comparison is limited to unambiguous declarations. | R, T |
| 72 | File & Folder Content Diff | Local directory trees only. Traversal is symlink-safe and bounded. | R, T |
| 73 | Archive Inspector | Archive-format coverage depends on the libarchive build. Selective extraction is no-overwrite. | R, T |
| 74 | Archive Safety Preflight | Container coverage depends on libarchive. Nested-content checks are bounded. | R, T |
| 75 | Cross-Platform Drive Preflight | Windows SACLs and copy-tool preservation remain unknown. POSIX network mounts cannot always be distinguished. | T |
| 76 | Filename Portability & Collision Resolver | Read-only; it suggests names and renames nothing. | R, T |
| 77 | Exact Duplicate Finder | Never deletes files. Hashing and traversal are bounded. | R, T |
| 78 | Near-Duplicate Document Finder | OCR runs only when explicitly configured. Extraction is bounded and reports coverage. | R, T |
| 79 | Verified File Splitter & Joiner | No-replace output. Join requires every chunk and the complete file to verify against a strict manifest. | R, T |
| 80 | Folder Snapshot & Manifest | Checksums are optional and require OpenSSL support. Manifests are integrity-checked. | R, T |

## I. Media and specialized content diagnostics

| # | Capability | Documented limits and unsupported cases | Evidence |
| ---: | --- | --- | --- |
| 81 | Audio Transcriber | Decodable formats follow the FFmpeg build. No model or runtime is bundled. Speaker grouping is not identity, and short or weak segments stay unlabeled. | R, T |
| 82 | Subtitle Synchronizer | SRT and WebVTT only. No built-in audio/video analysis engine. | R, T |
| 83 | Subtitle Encoding & Format Repair | SRT, WebVTT, and ASS only, in supported bounded encodings. | R, T |
| 84 | Audio Silence & Gap Inspector | Input is capped at 32 MiB, decoded PCM at 192 MiB and 8 million frames, duration at 10 minutes, and packets at 1 million. Trim export works only for classic RIFF/WAVE and safe extensible input, not RIFX, RF64, or compressed media. No re-encoding. | D |
| 85 | Loudness & Clipping Auditor | Codec availability follows the FFmpeg build. POSIX network mounts may be indistinguishable. Caps: 64 MiB input, 192 MiB decoded, 8 million frames, 10 minutes, 1 million packets. | T |
| 86 | Media Compatibility Doctor | Covers only MP4/QuickTime, AVI, WAVE, Matroska/WebM, and MPEG-TS. Codec-configuration coverage is partial and packets are not decoded. | R, T |
| 87 | Video Frame Contact Sheet & Extractor | Codec support follows the FFmpeg build. Remote-backed mounted filesystems are not distinguishable from local paths. | T |
| 88 | Media Metadata Privacy Cleaner | JPEG and PNG only. Pixel decoding and embedded-payload inspection are unsupported. | R, T |
| 89 | Corrupt Media Triage | MP4 and QuickTime only. It diagnoses structure and makes no repair or recovery claim. | R, T |
| 90 | Audio/Video Synchronization Diagnoser | Matching is heuristic. Unsynchronized source origins and variable frame rate are known caveats. Reports omit source paths. | R, T |

## J. Transfer, personal data, and workflows

| # | Capability | Documented limits and unsupported cases | Evidence |
| ---: | --- | --- | --- |
| 91 | Local Network Drop | Same-platform desktop clients. TCP transport uses numeric addresses only. A received file is committed only after size and SHA-256 verification. Capture providers differ by platform. | R, T |
| 92 | Cross-Device Handoff | Desktop-to-desktop is the initial scope. The receiver must consent before any payload bytes are sent. | R, T |
| 93 | VCF Contact Repair & Deduplicator | vCard 2.1, 3.0, and 4.0 only. Merges are review-only previews. | R, T |
| 94 | ICS Calendar Repair & Deduplicator | The preview normalizes line endings and folding only; it does not rewrite event semantics. | R, T |
| 95 | Email Archive Attachment Extractor | EML and MBOX only. Unsupported encodings or charsets fail explicitly. The native chooser limits to 1,000 archives. | R, T |
| 96 | Email Authentication Header Analyzer | Reports supplied SPF/DKIM/DMARC claims only; no cryptographic verification. No Public Suffix List. | R, T |
| 97 | Submission Package Validator | PDF facts come only from the qpdf-backed checks. Cryptographic signature/trust and non-PDF attachment contents are not validated. An in-process qpdf parse cannot be interrupted. Required PDF attachments are capped at 32 MiB each and 128 MiB total; the optional password file at 4 KiB. | R, D, T |
| 98 | Quick Capture Shelf | In-memory session only. File contents are not read. The shelf is discarded when the app exits. | R, T |
| 99 | Workflow Composer | A typed workflow model, not a general-purpose language. The registered adapter set is limited. | R, T |
| 100 | Batch Action Queue | 14-action local read-only adapter allowlist. UI limits are 1,000 items and four workers. Retries run only when the item is attested retry-safe. | R, T |
