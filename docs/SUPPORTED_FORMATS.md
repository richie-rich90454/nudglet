# Supported Formats

This matrix records the formats each capability advertises, using only explicit evidence from the capability registry descriptors, the capability documentation, or the implementation tracker. A format appears as supported only when one of those sources names it. Formats that are not listed for a capability are **not documented as supported**; that is not proof that they are rejected.

Conventions:

- **Platforms** restates the registry declaration. The registry declares Windows only for capabilities 31-57, no platform for 58, and Windows, macOS, and Linux for the rest. That is a descriptor declaration, not a statement that other platforms cannot run the code.
- **Engines/providers** lists registry dependencies. "(required)" and "(optional)" follow the registry's `optional` flag. Some implementations use additional libraries that the descriptor does not declare; those appear in the notes only when a capability document or the tracker names them.
- Every capability is currently `in_progress`. A listed format describes the advertised contract, not a verified build.
- "Not documented" means no source was found. It does not mean "unsupported".

## A. Screen, scanning, and visual extraction

| # | Capability | Input formats | Output formats | Engines/providers | Platforms | Unsupported or partial |
| ---: | --- | --- | --- | --- | --- | --- |
| 1 | Universal Code Reader | PNG, JPEG, BMP, TIFF, WebP; PDF pages through the PDFium helper; caller-supplied pixels; multiple images or PDFs for batch | Detections with symbology, raw payload, geometry, decoder metadata; optional text, URI, Wi-Fi, contact, GS1 interpretation | ZXing-C++ (required); PDFium helper worker (optional) | Windows, macOS, Linux | PDF input needs the installed helper; formats beyond the listed ones are not documented |
| 2 | QR & Barcode Payload Builder | Typed text, URL, vCard, Wi-Fi, UTC event, or product identifier; bounded JSON batch manifest | Decode-verified QR, Code 128, EAN-13, UPC-A raster; payload-free SVG or printable SVG sheet | ZXing-C++ (required) | Windows, macOS, Linux | Only QR and the named product barcode symbologies are documented |
| 3 | Screen-to-Table Extractor | PNG, JPEG, BMP, TIFF, WebP screenshot plus table crop; optional local OCR callback | Editable cell matrix; CSV, TSV, JSON export; OCR coverage findings | FFmpeg raster decoder (required); Tesseract OCR worker (optional) | Windows, macOS, Linux | OCR needs a separately installed Tesseract language pack |
| 4 | Scrolling Capture Stitcher | Overlapping raster captures or frames from a platform capture provider | Aligned long image; PDF page-slice plan; PPM (CLI), PNG/BMP and raster PDF (desktop) | FFmpeg raster decoder (required) | Windows, macOS, Linux | PDF output is a page-slice plan for a host encoder; sessions stop at 32 frames; Wayland capture needs a portal/PipeWire provider |
| 5 | Scan Batch Deskewer | PNG, JPEG, BMP, TIFF, WebP scans in caller order | RGBA previews; per-page findings; suggested page order; PPM and raster-only PDF (CLI) | FFmpeg raster decoder (required) | Windows, macOS, Linux | PDF export is raster-only |
| 6 | Document Photo Rectifier | PNG, JPEG, BMP, TIFF, WebP plus selected document corners | Corrected RGB preview; review metadata; PNG/PPM (desktop), PPM (CLI) | FFmpeg raster decoder (required) | Windows, macOS, Linux | Arbitrary page-surface dewarping is not implemented |
| 7 | Share Check | Caller-extracted text, metadata, and structure; optionally decoded RGB24 images and a local analysis callback | Category-only findings with opaque IDs; per-file coverage; category-only export | None declared (the implementation uses optional OCR and OpenCV face counting) | Windows, macOS, Linux | Face detection needs a user-selected cascade; several PDF text classes and attachment contents remain incomplete |
| 8 | Redaction Verifier | Caller-selected sensitive literals with opaque IDs; declared per-surface evidence; local PDFs through PDFium and qpdf | Match findings without values; per-surface coverage gaps; limited no-match statement | None declared (the implementation uses PDFium, qpdf, and optional Tesseract) | Windows, macOS, Linux | Binary attachments, unsupported encodings, and off-page, clipped, or occluded text classes remain incomplete |
| 9 | Visual Difference & Alignment | Two PNG, JPEG, BMP, TIFF, or WebP images; PDF pages in the desktop workflow; identity, translation, or affine alignment | Heatmap or overlay preview; pixel metrics and region grid; PPM preview export; bounded text report | FFmpeg raster decoder (required) | Windows, macOS, Linux | Reports pixel evidence only, not semantic or structural equivalence; embedded PDF text may include invisible or out-of-crop content |
| 10 | Visual Duplicate Clusterer | PNG, JPEG, BMP, TIFF, WebP images decoded to RGB24; recursive directory discovery (CLI) | Fingerprints; likely and uncertain pairs; connected clusters; bounded pair/cluster report | FFmpeg raster decoder (required) | Windows, macOS, Linux | Similarity is heuristic and uncertainty-labelled |

## B. PDF and document diagnostics

| # | Capability | Input formats | Output formats | Engines/providers | Platforms | Unsupported or partial |
| ---: | --- | --- | --- | --- | --- | --- |
| 11 | Upload Doctor | Upload profile plus caller observations; local file inspection; docs list recognized PDF, JPEG, PNG, TIFF, ZIP/Office/ODF, and UTF-8 text signatures | Profile issues and recommendations; corrected-copy proposals; CLI extension-copy publication | None declared | Windows, macOS, Linux | Only extension-copy corrections for recognized signature/extension pairs; other conversions are unsupported |
| 12 | Keep This Page Sharp | Local PDF up to 128 MiB and 512 pages; bounded JSON planner manifest | New optimized or compacted PDF; JSON report; optional PNG page preview through PDFium | None declared (the implementation uses qpdf and FFmpeg JPEG recompression) | Windows, macOS, Linux | Recompresses only standalone 8-bit DeviceRGB JPEG streams; the facts planner is estimate-only; encrypted, signed, annotated, and interactive-form PDFs are outside the writer contract |
| 13 | Table Rescue | PDF table cells or OCR/boundary evidence from scans or screenshots; reviewed corrections | Ranked editable candidates; CSV, TSV, JSON export | None declared (PDFium evidence; optional Tesseract) | Windows, macOS, Linux | Scanned-page OCR needs local Tesseract; OCR quality varies |
| 14 | PDF Structure Doctor | PDF | qpdf-backed structure findings; optional separately verified repair-candidate PDF | qpdf (required) | Windows, macOS, Linux | Not a complete ISO 32000 audit; rewrites do not preserve signatures |
| 15 | Searchable PDF Maker | PDF plus page geometry and OCR blocks; distinct local writer and verifier | New verified searchable PDF; coverage metrics | PDFium pinned SDK (required); Tesseract OCR (optional) | Windows, macOS, Linux | OCR provider is optional; third-party notice closure is pending |
| 16 | True PDF Redaction | PDF, selections, source facts; local writer and verifier | New redacted PDF only after verification; signature-invalidation and decryption limits | PDFium pinned SDK (required); qpdf (required) | Windows, macOS, Linux | Encrypted-source preview and image-target OCR are unavailable |
| 17 | PDF Geometry Normalizer | Local PDF; caller-resolved facts manifest | Normalized PDF copy; geometry plan; writer evidence | None declared (qpdf backend) | Windows, macOS, Linux | Rejects encrypted, signed, annotated, AcroForm, tagged, and other complex PDFs; does not render pages |
| 18 | PDF Font & Glyph Auditor | PDF | Font-resource inventory; ToUnicode presence; substitution-risk findings | qpdf (required) | Windows, macOS, Linux | Glyph coverage and text extraction are explicitly unavailable |
| 19 | PDF Form & Annotation Integrity Doctor | PDF | AcroForm fields, widget appearances, annotations, actions, link findings; coverage and unknown states | qpdf (required) | Windows, macOS, Linux | Does not render appearances, execute actions, or verify external destinations |
| 20 | PDF Submission Preflight | PDF plus submission profile; optional image-placement evidence | Submission findings and readiness report | qpdf (required) | Windows, macOS, Linux | Effective image DPI needs complete placement evidence; no PDF/A or signature-validity claim |

## C. Image integrity, metadata, and watermarks

| # | Capability | Input formats | Output formats | Engines/providers | Platforms | Unsupported or partial |
| ---: | --- | --- | --- | --- | --- | --- |
| 21 | Image Metadata & Privacy Auditor | Registry: JPEG, PNG. Doc: JPEG, PNG, WebP. Tracker: also classic TIFF | Metadata findings without values; removal preview; cleaned copy at a new path | None declared | Windows, macOS, Linux | TIFF evidence conflicts (doc says unsupported, tracker says supported); BigTIFF, GIF, HEIF, AVIF, and non-XMP compressed text are unsupported |
| 22 | Watermark Studio | Raster images or RGBA pixels; text or image mark with placement, opacity, scale, rotation | New watermarked PNG or single-page raster PDF; preview pixels or PNG | FFmpeg raster decoder (optional) | Windows, macOS, Linux | Raster output only; the built-in font is printable ASCII |
| 23 | Authorized Visible Watermark Cleanup | Raster pixels plus a manual mask; authority confirmation | Reconstructed RGB pixels; before/after RGBA preview; PNG repaired and comparison outputs | FFmpeg raster decoder and encoder (optional) | Windows, macOS, Linux | CLI requires 8-bit PNG and an exact-size P2/P5 grayscale mask; pixel-dependent and APNG metadata are dropped |
| 24 | AI Provenance Inspector | JPEG, PNG, WebP, classic TIFF, SVG | Metadata indicators; unverified or unsupported signature status; privacy-safe findings; CLI JSON | None declared | Windows, macOS, Linux | No full C2PA manifest, signature, trust, revocation, or content-binding verifier; GUID MD5 does not authenticate metadata |
| 25 | Image Color Profile Doctor | Standalone ICC/ICM; raw RGB24 with source and target profiles; embedded ICC from JPEG, PNG, WebP, classic TIFF (desktop) | Profile header/tag findings; converted raw RGB24; extracted .icc/.icm at a new path | None declared | Windows, macOS, Linux | LUT and color-managed conversion and full ICC conformance are pending; conversion does not preserve image-container metadata |
| 26 | Alpha Edge & Halo Repair | Raster image decoded to RGB24 plus alpha; optional matte and repair options | Heuristic findings; light, dark, checkerboard previews; new repaired PNG | FFmpeg raster decoder and PNG encoder (optional) | Windows, macOS, Linux | ICC profile and other source metadata are not preserved |
| 27 | Image Format Compatibility Doctor | JPEG, PNG, WebP, TIFF, GIF, SVG, HEIF/HEIC, AVIF; runtime FFmpeg codec registry | Container facts; decoder/encoder, depth, profile, transparency findings | FFmpeg image codec registry (optional) | Windows, macOS, Linux | HEIF/AVIF facts are limited; unknown essential properties remain incomplete; decode covers the first frame only |
| 28 | Animated Image Integrity Doctor | Animated GIF, APNG, WebP | Frame metadata; duplicate-frame findings; decode coverage | FFmpeg animation demuxer and image decoder (optional) | Windows, macOS, Linux | POSIX network mounts cannot be reliably distinguished; decode coverage depends on FFmpeg |
| 29 | EXIF Timestamp & Timezone Corrector | Registry: JPEG with EXIF dates. Tracker: JPEG, TIFF, PNG eXIf, WebP EXIF | Corrected date fields; hash-bound change records; optional verified JPEG copies | OpenSSL SHA-256 (optional) | Windows, macOS, Linux | HEIF/AVIF, XMP or GPS-only timestamps, and missing-tag insertion are unsupported; the registry advertises JPEG only |
| 30 | Image Print-Size Preflight | Numeric pixel width and height; optional DPI metadata; optional target dimensions and minimum PPI | Print-size, effective PPI, required pixels, and upscaling report | None declared | Windows, macOS, Linux | Opens no image file and does not resample; DPI is caller-entered |

## D. Text, writing, and document content

The registry declares Windows only for this category.

| # | Capability | Input formats | Output formats | Engines/providers | Platforms | Unsupported or partial |
| ---: | --- | --- | --- | --- | --- | --- |
| 31 | Unicode Detective | UTF-8 text, local text files, stdin | Human-readable or JSON diagnostic report | None declared | Windows (registry) | Only UTF-8 text is documented |
| 32 | Text Cleanup | UTF-8 text (argument, file, stdin) | Cleaned UTF-8 text; JSON change summary | None declared | Windows (registry) | Binary document parsing and rewriting are unsupported |
| 33 | Natural Rewrite / AI Humanizer | UTF-8 text | Deterministic preview; writing analysis; JSON report | Optional generative provider is not implemented | Windows (registry) | Only deterministic analysis exists |
| 34 | Terminology Consistency Auditor | UTF-8 text; JSON glossary | Terminology findings; JSON audit | None declared | Windows (registry) | Abbreviation detection is an uppercase-ASCII heuristic |
| 35 | Text Compare & Merge | Original and revised UTF-8 text; optional base, local, incoming | Change report; merge preview; three-way conflict report | None declared | Windows (registry) | UTF-8 text only; granularity and diff limits are reported |
| 36 | Citation & DOI Auditor | UTF-8 document text; bibliography section | Citation findings; DOI structure report; optional resolution and reachability | None declared | Windows (registry) | Network checks need explicit consent |
| 37 | Markdown Repair & Linter | UTF-8 Markdown text | Repaired Markdown preview; lint findings | None declared | Windows (registry) | Front-matter and Markdown parsing are heuristic |
| 38 | Markdown Asset & Link Auditor | Local directory tree (Markdown/HTML project) | Human-readable or JSON report | None declared | Windows (registry) | Full Markdown dialect rendering is out of scope; coverage can be incomplete |
| 39 | Email Thread Cleaner | Copied UTF-8 email conversation | Cleaned preview; JSON removal summary | None declared | Windows (registry) | No MIME or HTML parsing, no .eml containers, no localized formats or arbitrary signatures |
| 40 | Text & Document Secret Scrubber | UTF-8 text or file | Redacted text preview; JSON findings | None declared | Windows (registry) | Preview only; detection is heuristic |

## E. Structured data and developer utilities

The registry declares Windows only for this category.

| # | Capability | Input formats | Output formats | Engines/providers | Platforms | Unsupported or partial |
| ---: | --- | --- | --- | --- | --- | --- |
| 41 | Structured Data Workbench | UTF-8 JSON, YAML, TOML, XML, INI | Canonical preview; validation locations; semantic comparison | None declared | Windows (registry) | Canonicalization is bounded and source comments are not preserved |
| 42 | CSV Repair | UTF-8 delimited text or file | Row diagnostics; source preview; JSON report | None declared | Windows (registry) | UTF-8-only interpretation; POSIX mount classification is unreliable |
| 43 | CSV Locale & Type Normalizer | UTF-8 delimited text | Normalization candidates; JSON report | None declared | Windows (registry) | UTF-8 only; no workbook parsing or metadata preservation |
| 44 | JSONL / NDJSON Repair | UTF-8 JSONL or NDJSON | Recovered valid records; JSON repair findings | None declared | Windows (registry) | UTF-8 only; missing record contents are not inferred |
| 45 | JSON Schema Inference & Validator | UTF-8 JSON samples; JSON Schema document | Candidate Draft 2020-12 schema; validation findings with JSON Pointers | None declared | Windows (registry) | Only the supported Draft 2020-12 subset |
| 46 | Regex Workbench | UTF-8 text; RE2-compatible expression | Match ranges and captures; replacement preview; performance warnings | None declared | Windows (registry) | RE2 syntax only |
| 47 | Encoding & Line Ending Doctor | Text bytes up to 1 MiB | Encoding diagnosis; UTF-8 conversion preview; mojibake candidate | None declared | Windows (registry) | Legacy detection and mojibake repair are heuristic |
| 48 | JWT / JWS Inspector | Compact JWT or JWS token text | Decoded header and payload; signature-structure and claim diagnostics | None declared | Windows (registry) | No signature verification or policy validation |
| 49 | PEM & Certificate Bundle Inspector | PEM certificate, public-key, or bundle text | PEM boundary diagnostics; X.509 certificate metadata | None declared | Windows (registry) | No key math, signature, trust, hostname, or revocation validation; encrypted, OpenSSH, unknown PKCS#8, and multi-prime RSA are unsupported |
| 50 | OpenAPI Contract Diff | Previous and current OpenAPI 3.x JSON or YAML | Classified contract changes; severity totals | None declared | Windows (registry) | External references are not fetched; schemas are not fully evaluated |

## F. Project diagnostics and engineering workflows

| # | Capability | Input formats | Output formats | Engines/providers | Platforms | Unsupported or partial |
| ---: | --- | --- | --- | --- | --- | --- |
| 51 | Secret Scanner | Local directory tree | Redacted findings with paths and locations | None declared | Windows (registry for 51-57) | Heuristic detection; read-only |
| 52 | Log Timeline Correlator | Explicitly selected UTF-8 log files | Normalized timeline; duplicate and timestamp diagnostics | None declared | Windows (registry) | Missing timestamps are reported as incomplete input |
| 53 | Stack Trace Organizer | Selected UTF-8 crash-report files | Scrubbed previews; exact/similar groups; repeated locations | None declared | Windows (registry) | Parsing and redaction are heuristic |
| 54 | Git Patch & Conflict Inspector | Unified/Git patch text; original repository file contents | Read-only dry-run previews; patch findings | None declared | Windows (registry) | Never writes files |
| 55 | Configuration File Doctor | .env, INI, TOML, YAML, JSON files | Findings; value-redacted report | None declared | Windows (registry) | Other formats are unsupported; project inventory completeness is limited |
| 56 | Dependency License & SBOM Auditor | npm, Cargo, vcpkg manifests and lockfiles | Dependency graph; license inventory; findings; SPDX or CycloneDX JSON | None declared | Windows (registry) | Export contains values even when the UI conceals them; serialization is not interruptible |
| 57 | SQL Schema & Migration Diff | SQLite or PostgreSQL schema snapshots or one migration; explicit dialect | Findings; destructive-change classification | None declared | Windows (registry) | Conservative parser subset; SQL is never executed |
| 58 | Build Log Root-Cause Extractor | Compiler and build log text | Diagnostic summaries; root-cause candidates; cascade relationships | None declared | None declared (registry) | Heuristic; registry metadata is incomplete and no platform is declared |
| 59 | Binary & Hex Inspector | Local binary files | Hex/ASCII views; signatures; comparison; region extraction | None declared | Windows, macOS, Linux | Region extraction creates a new file; views are bounded |
| 60 | Release Artifact Preflight | Application package directory; expected release metadata | Package findings; bounded preflight report | None declared | Windows, macOS, Linux | Read-only; signature and provenance checks are limited |

## G. Links, web diagnostics, and network content

| # | Capability | Input formats | Output formats | Engines/providers | Platforms | Unsupported or partial |
| ---: | --- | --- | --- | --- | --- | --- |
| 61 | Link Rescue | HTTP(S) URLs or components; HTML canonical-link document; optional network resolution | Normalized URLs; duplicate parameter names; optional short-link destination | None declared | Windows, macOS, Linux | Short-link resolution needs explicit consent and stays one hop |
| 62 | Redirect Chain Auditor | HTTP(S) URLs, network checks after disclosure | Redirect hops with statuses; cross-domain, downgrade, loop, blocked-target, and final-destination findings | None declared | Windows, macOS, Linux | Only public targets; private-network access is blocked |
| 63 | Domain Homograph Inspector | Bare Unicode or Punycode domain; optional comparison domain | IDNA Unicode, ASCII, per-label forms; UTS #39 skeleton, script-mixing, confusable findings | None declared | Windows, macOS, Linux | Heuristic; never claims a domain is malicious |
| 64 | Batch Link Extractor & Deduplicator | Selected UTF-8 text files, text argument, stdin | Normalized deduplicated HTTP(S) URLs; plain-text, CSV, JSON, Markdown export | None declared | Windows, macOS, Linux | Extracts HTTP(S) URLs only |
| 65 | Broken Link Checker | Markdown/HTML documents or local project; optional supplied URLs and consent | Local findings; remote status categories | None declared | Windows, macOS, Linux | Remote checks require consent and report categories only |
| 66 | HAR Privacy Sanitizer | HAR 1.2 JSON file or stdin | Sanitized HAR; redaction counts and structural findings | None declared | Windows, macOS, Linux | HAR 1.2 only |
| 67 | HAR Timeline Explorer | HAR 1.2 JSON file or stdin | Timeline; status, resource, redirect, repeated-request summaries; transfer sizes | None declared | Windows, macOS, Linux | HAR 1.2 only |
| 68 | HTTP Response Diagnoser | Pasted or local HTTP/1.0 or HTTP/1.1 request and response messages; optional caller-reported TLS/transport failure | Status, header, content, redirect, CORS, and payload findings; redacted JSON report at a new file | None declared | Windows, macOS, Linux | Does not send requests; HTTP/1.x messages only |
| 69 | DNS & TLS Diagnoser | Bare DNS hostname | A, AAAA, CNAME, MX, TXT answers with TTLs; TLS certificate report; private-address detection | c-ares, libcurl (OpenSSL backend), OpenSSL (required) | Windows, macOS, Linux | Requires explicit network consent; only the listed record types |
| 70 | URL Query Inspector & Diff | Absolute HTTP(S) URL; optional comparison URL; optional edits | Decoded parameters; semantic differences; edited URL preview; sensitive-value redaction | None declared | Windows, macOS, Linux | Offline only; values are redacted by default |

## H. Files, archives, and cross-platform compatibility

| # | Capability | Input formats | Output formats | Engines/providers | Platforms | Unsupported or partial |
| ---: | --- | --- | --- | --- | --- | --- |
| 71 | File Identity & Signature Doctor | Local files; registry lists PDF, PNG, JPEG, GIF, ZIP, ZIP-based documents, GZIP, 7z, RAR, ELF, SQLite, OLE, Mach-O, BMP, TIFF, WASM, CAB, ICO, WebP, WAVE, AVI, MP4 family | Human-readable or JSON diagnostic report | None declared | Windows, macOS, Linux | Detection beyond the advertised list is not documented |
| 72 | File & Folder Content Diff | Local directory trees | Added, removed, changed, renamed, metadata findings; report | None declared | Windows, macOS, Linux | Local trees only |
| 73 | Archive Inspector | Supported archive file; optional entry indexes and destination | Member metadata; integrity results; selective extraction without overwrite | libarchive (optional) | Windows, macOS, Linux | Available archive formats depend on the libarchive build |
| 74 | Archive Safety Preflight | Supported archive file | Safety findings; extraction disposition; truncation indicators | libarchive (optional), ICU (optional) | Windows, macOS, Linux | Depends on libarchive for container coverage |
| 75 | Cross-Platform Drive Preflight | Local directory tree and target profile | Portability findings; report | ICU (optional) | Windows, macOS, Linux | Windows SACLs and copy-tool preservation remain unknown |
| 76 | Filename Portability & Collision Resolver | Local directory tree | Portable path proposals; collision and naming reasons | ICU (optional) | Windows, macOS, Linux | Read-only suggestions; nothing is renamed |
| 77 | Exact Duplicate Finder | Local directory tree | Duplicate groups with SHA-256 evidence; scan statistics | OpenSSL (optional) | Windows, macOS, Linux | Never deletes files |
| 78 | Near-Duplicate Document Finder | Text, XML/XHTML, DOCX, ODT, PDF, supported raster images; optional caller-configured PDF text and OCR engines | NFKC fingerprints; similarity scores; review groups with coverage | ICU, libarchive, pugixml (optional) | Windows, macOS, Linux | OCR only when explicitly configured; extraction is bounded |
| 79 | Verified File Splitter & Joiner | Ordinary file plus output directory, or verified manifest plus destination | Chunk files; versioned manifest; verified reconstructed file | OpenSSL, nlohmann/json (optional) | Windows, macOS, Linux | Outputs are no-replace; join requires full verification |
| 80 | Folder Snapshot & Manifest | Local directory tree; optional existing manifest | Inventory; optional checksummed manifest; comparison report | OpenSSL, nlohmann/json (optional) | Windows, macOS, Linux | Checksums require OpenSSL support |

## I. Media and specialized content diagnostics

| # | Capability | Input formats | Output formats | Engines/providers | Platforms | Unsupported or partial |
| ---: | --- | --- | --- | --- | --- | --- |
| 81 | Audio Transcriber | Bounded local audio or video input with media type; caller-selected Whisper model or provider | Timestamped segments with confidence; plain text, SRT, WebVTT, searchable JSON at new paths; coverage findings | whisper.cpp (optional) | Windows, macOS, Linux | Decodable formats follow the FFmpeg build; no model or runtime is bundled; speaker labels are not identities |
| 82 | Subtitle Synchronizer | SRT or WebVTT; optional caller timing references | Adjusted subtitle preview; timing findings; optional A/V alignment suggestions | None declared | Windows, macOS, Linux | No built-in audio/video analysis engine |
| 83 | Subtitle Encoding & Format Repair | SRT, WebVTT, or ASS in supported bounded encodings | UTF-8 normalized preview; cue, timestamp, overlap, encoding findings | ICU (optional) | Windows, macOS, Linux | Only these subtitle formats and supported encodings |
| 84 | Audio Silence & Gap Inspector | Registry: RIFF/WAVE PCM or IEEE float. Doc: classic/extensible/RIFX/RF64 WAVE and FFmpeg-decoded media | Signal findings; optional new trimmed RIFF/WAVE | None declared | Windows, macOS, Linux | Trim export only for classic RIFF/WAVE and safe extensible input; not RIFX, RF64, or compressed media |
| 85 | Loudness & Clipping Auditor | RIFF/WAVE PCM/IEEE float or raw PCM with declared format; FFmpeg best audio stream (tracker) | BS.1770-5 loudness, peaks, LRA, per-channel report | None declared | Windows, macOS, Linux | Codec availability follows the FFmpeg build; POSIX mounts may be indistinguishable |
| 86 | Media Compatibility Doctor | MP4/QuickTime, AVI, WAVE, Matroska/WebM, MPEG-TS | Container and stream inventory; least-destructive correction suggestions | None declared | Windows, macOS, Linux | Only these containers; codec-configuration coverage is partial |
| 87 | Video Frame Contact Sheet & Extractor | Video supported by the local demux/decode backend | Timestamp-labelled PPM frames; PPM contact sheet; scene-change suggestions | None declared | Windows, macOS, Linux | Codec support follows the FFmpeg build; remote-backed mounts are not distinguishable |
| 88 | Media Metadata Privacy Cleaner | Complete JPEG or PNG | Privacy-safe findings; optional cleaned JPEG or PNG at a new path | None declared | Windows, macOS, Linux | No pixel decoding or embedded-payload inspection |
| 89 | Corrupt Media Triage | MP4 or QuickTime | Structural and sample-index findings; per-track counts | None declared | Windows, macOS, Linux | No packet decoding, playback validation, or repair |
| 90 | Audio/Video Synchronization Diagnoser | Caller-measured event times; optional presentation timestamps and frame rates; local A/V through FFmpeg in the workspace and CLI | Offset, drift, cadence, discontinuity, frame-rate findings; correction math | None declared | Windows, macOS, Linux | Heuristic matching; unsynchronized origins and VFR are caveats |

## J. Transfer, personal data, and workflows

| # | Capability | Input formats | Output formats | Engines/providers | Platforms | Unsupported or partial |
| ---: | --- | --- | --- | --- | --- | --- |
| 91 | Local Network Drop | Selected local interface; QR pairing invitation; files for transfer; optional staging destination | Encrypted transfer chunks; staged verified file; session receipt | OpenSSL, native TCP sockets (optional) | Windows, macOS, Linux | Numeric-address-only TCP; camera providers differ by platform |
| 92 | Cross-Device Handoff | Files, text, links, images, or operation results with privacy levels; paired desktop device | Encrypted offer; accepted payloads; completion receipt | OpenSSL, native TCP sockets (optional) | Windows, macOS, Linux | Desktop-to-desktop only |
| 93 | VCF Contact Repair & Deduplicator | vCard 2.1, 3.0, or 4.0 in a supported encoding | Value-free findings; canonical and merge previews | ICU (optional) | Windows, macOS, Linux | Only these vCard versions |
| 94 | ICS Calendar Repair & Deduplicator | iCalendar file in UTF-8, BOM-marked UTF-16, or an explicit ICU encoding | Event, duplicate, timestamp, recurrence, timezone findings; UTF-8 preview | ICU (optional) | Windows, macOS, Linux | The preview normalizes line framing only, not event semantics |
| 95 | Email Archive Attachment Extractor | EML messages; line-delimited MBOX mailboxes | Extracted attachments; SHA-256 manifest | None declared | Windows, macOS, Linux | Unsupported charsets fail; the native chooser limits to 1,000 archives |
| 96 | Email Authentication Header Analyzer | RFC 5322 message or header text | Reported SPF/DKIM/DMARC claims; alignment candidates; Received summaries | None declared | Windows, macOS, Linux | Offline only; no cryptographic verification; no Public Suffix List |
| 97 | Submission Package Validator | Local package directory; UTF-8 JSON requirements; optional password file | Missing-file, name, format, size, and document findings; readiness report | ICU (optional) | Windows, macOS, Linux | PDF facts come from qpdf only; signature trust and non-PDF attachment contents are not validated |
| 98 | Quick Capture Shelf | Local file or image references, HTTP(S) URLs, text, operation results; retention choice | In-memory shelf items; retention, removal, expiration summaries | None declared | Windows, macOS, Linux | Session only; file contents are not read; discarded on exit |
| 99 | Workflow Composer | Ordered workflow definition with typed inputs and outputs; registered operations | Validation and dry preview; execution report; reusable templates | None declared | Windows, macOS, Linux | A typed workflow format, not a general-purpose language; the adapter set is limited |
| 100 | Batch Action Queue | Selected input files; registered operation IDs; typed options and resource keys; concurrency and retry policy | Per-item progress and states; stable-order output manifest | None declared | Windows, macOS, Linux | A 14-action local read-only adapter allowlist; UI limit is 1,000 items and four workers |
