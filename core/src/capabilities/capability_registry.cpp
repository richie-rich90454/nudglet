// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/capabilities/capability_registry.h"

#include <algorithm>
#include <array>
#include <cctype>

namespace nudglet::capabilities {
namespace {

constexpr std::array<std::string_view, 1> kTextInputs{"UTF-8 text, local text files, or stdin"};
constexpr std::array<std::string_view, 1> kTextCleanupInputs{"UTF-8 text (argument, regular file, or stdin)"};
constexpr std::array<std::string_view, 1> kEmailThreadInputs{
    "Copied UTF-8 email conversation (argument, regular file, or stdin)"};
constexpr std::array<std::string_view, 1> kSecretScrubberInputs{
    "UTF-8 text or local UTF-8 text file (argument, regular file, or stdin)"};
constexpr std::array<std::string_view, 1> kCsvRepairInputs{
    "UTF-8 delimited text or local UTF-8 text file (argument, regular file, or stdin)"};
constexpr std::array<std::string_view, 1> kCsvLocaleInputs{
    "UTF-8 delimited text (argument, regular file, or stdin)"};
constexpr std::array<std::string_view, 1> kStructuredDataInputs{
    "UTF-8 JSON, YAML, TOML, XML, or INI text (argument, regular file, or stdin)"};
constexpr std::array<std::string_view, 1> kJsonlInputs{
    "UTF-8 JSONL or NDJSON text (argument, regular file, or stdin)"};
constexpr std::array<std::string_view, 1> kEncodingDoctorInputs{
    "Text bytes up to 1 MiB (argument, regular file, or stdin)"};
constexpr std::array<std::string_view, 2> kJsonSchemaInputs{
    "UTF-8 JSON samples (argument, regular file, or stdin)", "UTF-8 JSON Schema document"};
constexpr std::array<std::string_view, 1> kRegexInputs{"UTF-8 text and an RE2-compatible expression"};
constexpr std::array<std::string_view, 2> kJsonSchemaOutputs{
    "Candidate JSON Schema Draft 2020-12 document", "Bounded validation findings with JSON Pointers"};
constexpr std::array<std::string_view, 2> kRegexOutputs{
    "Match byte ranges and capture-group previews", "Bounded replacement preview and performance warnings"};
constexpr std::array<std::string_view, 1> kJwtInputs{"Compact JWT or JWS token text"};
constexpr std::array<std::string_view, 2> kJwtOutputs{"Decoded header and payload preview",
                                                      "Signature structure and claim diagnostics"};
constexpr std::array<std::string_view, 1> kPemInputs{"PEM certificate, public-key, or bundle text"};
constexpr std::array<std::string_view, 2> kPemOutputs{"PEM boundary and block diagnostics",
                                                      "Bounded X.509 certificate metadata"};
constexpr std::array<std::string_view, 2> kOpenApiInputs{"Previous OpenAPI 3.x JSON or YAML document",
                                                         "Current OpenAPI 3.x JSON or YAML document"};
constexpr std::array<std::string_view, 2> kOpenApiOutputs{"Classified API contract changes",
                                                          "Breaking, non-breaking, and informational totals"};
constexpr std::array<std::string_view, 1> kSecretScannerOutputs{
    "Redacted likely-secret findings with relative paths and source locations"};
constexpr std::array<std::string_view, 1> kLogTimelineInputs{"Explicitly selected UTF-8 log files"};
constexpr std::array<std::string_view, 2> kLogTimelineOutputs{
    "Normalized event timeline with source locations", "Duplicate and timestamp diagnostics"};
constexpr std::array<std::string_view, 1> kStackTraceInputs{"Selected UTF-8 crash report files"};
constexpr std::array<std::string_view, 3> kStackTraceOutputs{
    "Bounded scrubbed stack previews", "Exact and similar failure groups", "Repeated source locations"};
constexpr std::array<std::string_view, 2> kGitPatchInputs{
    "Unified/Git patch text", "Explicitly selected original repository file contents"};
constexpr std::array<std::string_view, 2> kGitPatchOutputs{
    "Read-only in-memory dry-run previews",
    "Patch structure, context, path, conflict, and whitespace findings"};
constexpr std::array<std::string_view, 1> kConfigurationDoctorInputs{
    "Explicitly selected .env, INI, TOML, YAML, or JSON configuration files"};
constexpr std::array<std::string_view, 2> kConfigurationDoctorOutputs{
    "Configuration findings with relative paths and source locations",
    "Value-redacted human-readable or JSON report"};
constexpr std::array<std::string_view, 1> kBuildLogInputs{"Explicitly supplied compiler and build log text"};
constexpr std::array<std::string_view, 3> kBuildLogOutputs{
    "Bounded diagnostic summaries with source locations",
    "Likely root-cause candidates with confidence labels", "Likely cascading diagnostic relationships"};
constexpr std::array<std::string_view, 1> kDependencySbomInputs{
    "Explicitly selected npm, Cargo, or vcpkg manifests and lockfiles"};
constexpr std::array<std::string_view, 3> kDependencySbomOutputs{
    "Dependency graph and declared SPDX license inventory",
    "Sanitized unresolved dependency and license findings",
    "Deterministic SPDX or CycloneDX JSON generated on explicit request"};
constexpr std::array<std::string_view, 2> kSqlSchemaInputs{
    "Previous and current SQL schema snapshots, or one migration script",
    "Explicit SQLite or PostgreSQL dialect selection"};
constexpr std::array<std::string_view, 2> kSqlSchemaOutputs{
    "Read-only schema and migration findings with source locations",
    "Potentially destructive change classification without SQL execution"};
constexpr std::array<std::string_view, 1> kReleaseArtifactInputs{
    "Explicitly selected application package directory and expected release metadata"};
constexpr std::array<std::string_view, 2> kReleaseArtifactOutputs{
    "Package completeness, architecture, naming, and duplicate-file findings",
    "Bounded read-only release preflight report with declared limitations"};
constexpr std::array<std::string_view, 2> kLinkRescueInputs{
    "Explicit HTTP(S) URLs, URL components, or a selected HTML canonical-link document",
    "Optional short-link resolution after explicit network consent"};
constexpr std::array<std::string_view, 3> kLinkRescueOutputs{
    "Normalized URLs with tracking parameters removed and functional parameters preserved",
    "Duplicate query-parameter names without returning parameter values",
    "Optional public-host short-link destination after bounded redirect resolution"};
constexpr std::array<std::string_view, 1> kRedirectAuditInputs{
    "Explicit HTTP(S) URLs with network checks authorized after disclosure"};
constexpr std::array<std::string_view, 2> kRedirectAuditOutputs{
    "Bounded redirect hops with URLs and HTTP status codes",
    "Cross-domain changes, HTTPS downgrades, redirect loops, blocked targets, and final destinations"};
constexpr std::array<std::string_view, 2> kDomainHomographInputs{
    "Bare Unicode or Punycode domain name", "Optional user-supplied comparison domain"};
constexpr std::array<std::string_view, 2> kDomainHomographOutputs{
    "Validated IDNA Unicode, ASCII, and per-label representations",
    "UTS #39 visual skeleton, script-mixing, and confusable-character findings with heuristic confidence"};
constexpr std::array<std::string_view, 1> kBatchLinkInputs{
    "Explicitly selected supported UTF-8 text files, text argument, or standard input"};
constexpr std::array<std::string_view, 2> kBatchLinkOutputs{
    "Normalized and deduplicated HTTP(S) URLs with first-source locations and occurrence counts",
    "Bounded plain-text, CSV, JSON, or Markdown export"};
constexpr std::array<std::string_view, 2> kBrokenLinkInputs{
    "Explicitly selected Markdown/HTML documents or a local project directory",
    "Optional supplied HTTP(S) URLs and explicit consent before public network checks"};
constexpr std::array<std::string_view, 2> kBrokenLinkOutputs{
    "Local-link findings with source file and line locations",
    "Remote status categories for dead links, redirects, timeouts, authentication, DNS, and temporary errors"};
constexpr std::array<std::string_view, 2> kUrlQueryInputs{
    "One absolute HTTP(S) URL and optional comparison URL",
    "Optional ordered set, append, and remove parameter edits"};
constexpr std::array<std::string_view, 3> kUrlQueryOutputs{
    "Decoded query parameters with duplicate and missing-value positions",
    "Semantic parameter differences and review-only edited URL preview",
    "Sensitive-value redaction by default with explicit reveal control"};
constexpr std::array<std::string_view, 1> kHarSanitizerInputs{
    "Explicitly selected HAR 1.2 JSON file or standard input"};
constexpr std::array<std::string_view, 2> kHarSanitizerOutputs{
    "Sanitized HAR JSON preserving request, response, timing, and archive structure",
    "Redaction counts and structural findings without matched values"};
constexpr std::array<std::string_view, 1> kHarTimelineInputs{"Explicitly selected HAR 1.2 JSON file or standard input"};
constexpr std::array<std::string_view, 3> kHarTimelineOutputs{
    "Request-order entries and chronological request order with timing breakdowns",
    "HTTP status, resource type, redirect chain, and repeated-request summaries",
    "HAR-reported request and response transfer-size aggregates with availability counts"};
constexpr std::array<std::string_view, 2> kHttpResponseInputs{
    "Pasted or explicitly selected local HTTP/1.0 or HTTP/1.1 request and response messages",
    "Optional caller-reported TLS or transport failure and expected statuses"};
constexpr std::array<std::string_view, 3> kHttpResponseOutputs{
    "Bounded status, header, content-type, encoding, redirect, and payload findings",
    "CORS diagnostics based on supplied request context without sending a request",
    "Redacted JSON report written to a new file, with redirect hostnames hidden by default"};
constexpr std::array<std::string_view, 2> kArchiveInspectorInputs{
    "Explicitly selected supported archive file",
    "Optional selected entry indexes and existing extraction destination"};
constexpr std::array<std::string_view, 2> kArchiveInspectorOutputs{
    "Archive format, bounded member metadata, and per-entry integrity results",
    "Selected safe regular files and directories extracted without overwriting existing paths"};
constexpr std::array<std::string_view, 1> kArchiveSafetyInputs{"Explicitly selected supported archive file"};
constexpr std::array<std::string_view, 2> kArchiveSafetyOutputs{
    "Bounded archive findings for unsafe paths, collisions, links, expansion, and nested archives",
    "Integrity and extraction-safety disposition with coverage-truncation indicators"};
constexpr std::array<std::string_view, 2> kVerifiedSplitterInputs{
    "Explicitly selected ordinary file and existing output directory, or verified manifest and destination path"};
constexpr std::array<std::string_view, 3> kVerifiedSplitterOutputs{
    "Bounded chunk files with stable identifiers and SHA-256 checksums",
    "Versioned manifest with original metadata and complete-file SHA-256",
    "Reconstructed file created only after every chunk and the complete file verify"};
constexpr std::array<std::string_view, 1> kSubtitleRepairInputs{
    "Explicitly selected SRT, WebVTT, or ASS subtitle file in supported bounded encodings"};
constexpr std::array<std::string_view, 2> kSubtitleRepairOutputs{
    "UTF-8 normalized subtitle preview with conservative timestamp and numbering repairs",
    "Cue, timestamp, overlap, encoding, and format findings with source locations"};
constexpr std::array<std::string_view, 1> kSubtitleSyncInputs{
    "Explicitly selected SRT or WebVTT subtitle file and optional caller-supplied timing references"};
constexpr std::array<std::string_view, 2> kSubtitleSyncOutputs{
    "Review-only adjusted subtitle preview with unchanged cue order and text",
    "Bounded cue timing findings and optional measured audio/video alignment suggestions"};
constexpr std::array<std::string_view, 1> kAudioGapInputs{
    "Explicitly selected RIFF/WAVE PCM or IEEE-float audio file"};
constexpr std::array<std::string_view, 2> kAudioTranscriberInputs{
    "Explicitly selected bounded local audio or video input and media type",
    "Caller-selected local Whisper model or provider with explicit provider-specific consent"};
constexpr std::array<std::string_view, 3> kAudioTranscriberOutputs{
    "Timestamped transcript segments with per-segment confidence and coverage",
    "New plain-text, SRT, WebVTT, or searchable JSON transcript without replacing existing files",
    "Provider disclosure, search results, and incomplete-coverage findings"};
constexpr std::array<DependencyDescriptor, 1> kAudioTranscriberDependencies{{
    {"whisper.cpp local recognition engine", true}}};
constexpr std::array<std::string_view, 2> kAudioGapOutputs{
    "Silence, low-volume, gap, abrupt-transition, and repeated-sample-region findings",
    "Optional new RIFF/WAVE file with suggested leading and trailing silence trimmed"};
constexpr std::array<std::string_view, 2> kLoudnessInputs{
    "Explicitly selected RIFF/WAVE PCM/IEEE-float file or interleaved raw PCM with declared sample format, rate, and channel order"};
constexpr std::array<std::string_view, 2> kLoudnessOutputs{
    "BS.1770-5 integrated loudness, sample peak, four-phase true-peak estimate, and EBU Tech 3342 loudness range",
    "Per-channel RMS/peaks, full-scale evidence, LFE handling, and exact measurement coverage"};
constexpr std::array<std::string_view, 1> kVideoFrameInputs{
    "Explicitly selected video file supported by the configured local demux/decode backend"};
constexpr std::array<std::string_view, 2> kVideoFrameOutputs{
    "Timestamp-labelled PPM frame images created exclusively in a selected output directory",
    "Timestamped PPM contact sheet and heuristic scene-change suggestions"};
constexpr std::array<std::string_view, 1> kMediaMetadataPrivacyInputs{
    "Explicitly selected complete JPEG or PNG image"};
constexpr std::array<std::string_view, 2> kMediaMetadataPrivacyOutputs{
    "Privacy-safe metadata block findings without exposing metadata values",
    "Optional cleaned JPEG or PNG copy created at a new path without replacing existing files"};
constexpr std::array<std::string_view, 1> kMediaCompatibilityInputs{
    "Explicitly selected bounded local MP4/QuickTime, AVI, WAVE, Matroska/WebM, or MPEG-TS file"};
constexpr std::array<std::string_view, 2> kMediaCompatibilityOutputs{
    "Container and audio/video/subtitle stream compatibility inventory with explicit field availability",
    "Least-destructive target-preset correction suggestions without changing the source"};
constexpr std::array<std::string_view, 1> kCorruptMediaTriageInputs{
    "Explicitly selected bounded MP4 or QuickTime media file"};
constexpr std::array<std::string_view, 2> kCorruptMediaTriageOutputs{
    "Container structure and classic sample-index consistency findings with byte locations",
    "Per-track sample/chunk counts and index coverage indicators"};
constexpr std::array<std::string_view, 2> kAudioVideoSyncInputs{
    "Caller-measured matched audio/video event times on a common millisecond timeline",
    "Optional audio/video presentation timestamps and declared/expected video frame rates"};
constexpr std::array<std::string_view, 2> kAudioVideoSyncOutputs{
    "Constant offset, linear drift, cadence variation, timestamp discontinuity, and frame-rate findings",
    "Measured offset/drift correction math and optional timestamp scaling suggestion"};
constexpr std::array<std::string_view, 3> kLocalNetworkDropInputs{
    "Selected local network interface and a short-lived, single-use QR pairing invitation",
    "Explicit two-device safety-code confirmation and selected files for transfer",
    "Optional cancellation and receiver-selected private staging destination"};
constexpr std::array<std::string_view, 3> kLocalNetworkDropOutputs{
    "Encrypted, authenticated, bounded file chunks over a native local TCP connection",
    "Receiver-side staged file committed only after size and SHA-256 verification",
    "Session-scoped device confirmation, progress counts, expiry, cancellation, and receipt"};
constexpr std::array<std::string_view, 3> kCrossDeviceHandoffInputs{
    "Selected files, text, links, images, or operation results with caller-declared privacy levels",
    "Explicit sender consent, sensitive-content confirmation where required, and paired desktop device",
    "Receiver's authenticated selection decision before any payload bytes are sent"};
constexpr std::array<std::string_view, 3> kCrossDeviceHandoffOutputs{
    "Encrypted selected-content offer and only the payloads accepted by the receiver",
    "Authenticated per-payload completion receipt after receiver staging and digest verification",
    "Reviewable status and cancellation state without logging content or pairing secrets"};
constexpr std::array<std::string_view, 2> kQuickCaptureShelfInputs{
    "Explicitly selected local file or image references, HTTP(S) URLs, bounded text, or operation results",
    "User-selected temporary retention duration and shelf action"};
constexpr std::array<std::string_view, 2> kQuickCaptureShelfOutputs{
    "In-memory, bounded temporary shelf items with stable session identifiers and expiration times",
    "Retention, removal, and expiration summaries without copying or modifying source files"};
constexpr std::array<std::string_view, 2> kImageMetadataAuditorInputs{
    "Explicitly selected bounded JPEG or PNG byte streams",
    "Optional location, device, timestamp, software, authorship, or all-supported metadata removal and PNG time correction"};
constexpr std::array<std::string_view, 2> kImageMetadataAuditorOutputs{
    "EXIF, IPTC, XMP, PNG text/time and opaque metadata findings without metadata values",
    "Selective byte-preserving preview with removal coverage and explicit block-level collateral limitations"};
constexpr std::array<std::string_view, 2> kAuthorizedWatermarkCleanupInputs{
    "Explicitly selected raster pixels and a manually drawn bounded mask",
    "Explicit confirmation that the user owns the image or has permission to edit it"};
constexpr std::array<std::string_view, 3> kAuthorizedWatermarkCleanupOutputs{
    "Locally reconstructed RGB pixels with unmasked pixels and alpha preserved",
    "Aligned before-and-after RGBA preview crop and effective mask",
    "Bounded work, repair coverage, and selected inpainting method"};
constexpr std::array<DependencyDescriptor, 1> kAuthorizedWatermarkCleanupDependencies{
    {{"FFmpeg raster decoder and encoder", false}}};
constexpr std::array<std::string_view, 2> kWatermarkStudioInputs{
    "Explicitly selected supported raster images or caller-supplied bounded RGBA pixels",
    "Visible text or image mark, placement, opacity, scale, rotation, and output format"};
constexpr std::array<std::string_view, 3> kWatermarkStudioOutputs{
    "New watermarked PNG or single-page raster PDF with source pixels preserved separately",
    "Bounded preview pixels and optional PNG preview artifact",
    "Per-item batch status and explicit output limitations"};
constexpr std::array<DependencyDescriptor, 1> kWatermarkStudioDependencies{{{"FFmpeg raster decoder", false}}};
constexpr std::array<std::string_view, 2> kWorkflowComposerInputs{
    "Ordered workflow definition with typed inputs, outputs, steps, conditions, and validation rules",
    "Typed runtime input values and explicitly registered operation implementations"};
constexpr std::array<std::string_view, 3> kWorkflowComposerOutputs{
    "Validation report and non-executing dry preview of conditions and unresolved outputs",
    "Bounded execution report with per-step outputs, progress, failure policy, and cancellation state",
    "Reusable validated workflow templates with typed default inputs"};
constexpr std::array<std::string_view, 2> kImagePrintPreflightInputs{
    "Pixel width and height plus optional independently reported DPI metadata",
    "Optional target print dimensions and minimum required pixels per inch"};
constexpr std::array<std::string_view, 2> kImageFormatCompatibilityInputs{
    "Explicitly selected bounded JPEG, PNG, WebP, TIFF, GIF, SVG, HEIF/HEIC, or AVIF file",
    "Runtime FFmpeg decoder and encoder registry for installed image codecs"};
constexpr std::array<std::string_view, 2> kImageFormatCompatibilityOutputs{
    "Bounded container facts for dimensions, sample depth, embedded color profile, and transparency",
    "Runtime decoder/encoder, depth, profile, and transparency capability findings with scan limits"};
constexpr std::array<DependencyDescriptor, 1> kImageFormatCompatibilityDependencies{{
    {"FFmpeg image codec registry", false}}};
constexpr std::array<std::string_view, 1> kAnimatedImageIntegrityInputs{
    "Explicitly selected bounded animated GIF, APNG, or WebP file"};
constexpr std::array<std::string_view, 2> kAnimatedImageIntegrityOutputs{
    "Frame dimensions, timing, disposal, blending, palette, transparency, and loop metadata",
    "Bounded container and full-canvas decoded-frame duplicate findings with decode coverage"};
constexpr std::array<DependencyDescriptor, 1> kAnimatedImageIntegrityDependencies{{
    {"FFmpeg animation demuxer and image decoder", false}}};
constexpr std::array<std::string_view, 2> kExifTimestampCorrectorInputs{
    "Explicitly selected bounded JPEG images with parseable EXIF date fields",
    "Explicit source/target UTC offsets, manual DST adjustments, camera drift, or signed time/date corrections"};
constexpr std::array<std::string_view, 3> kExifTimestampCorrectorOutputs{
    "Previewable DateTime, DateTimeOriginal, and DateTimeDigitized corrections with field-level offsets",
    "Reversible hash-bound change records and verification that unrelated JPEG bytes remain unchanged",
    "Optional verified JPEG copies created at new paths without replacing existing files"};
constexpr std::array<DependencyDescriptor, 1> kExifTimestampCorrectorDependencies{{
    {"OpenSSL SHA-256", false}}};
constexpr std::array<std::string_view, 1> kAiProvenanceInputs{
    "Explicitly selected bounded JPEG, PNG, WebP, classic TIFF, or SVG image"};
constexpr std::array<std::string_view, 3> kAiProvenanceOutputs{
    "Bounded metadata indicators for generation, editing, embedded tools, and C2PA manifest blocks",
    "Explicit unverified or unsupported signature status without claiming image origin",
    "Privacy-safe findings with metadata values omitted by default and scan limitations"};
constexpr std::array<std::string_view, 2> kAlphaEdgeInputs{
    "Explicitly selected bounded raster image decoded to RGB24 and straight-alpha planes",
    "Optional explicit matte, premultiplied-alpha assumption, conservative alpha smoothing, or transparent-color bleed"};
constexpr std::array<std::string_view, 3> kAlphaEdgeOutputs{
    "Heuristic edge, halo, matte, premultiplied-alpha, fringe, and irregular-boundary findings",
    "Light, dark, and checkerboard previews plus an optional new repaired PNG",
    "Explicit scan limits and metadata/profile preservation limitations"};
constexpr std::array<DependencyDescriptor, 2> kAlphaEdgeDependencies{{
    {"FFmpeg raster decoder", false}, {"FFmpeg PNG encoder", false}}};
constexpr std::array<std::string_view, 2> kImageColorProfileInputs{
    "Explicitly selected bounded standalone ICC/ICM profile and optional caller-supplied pixel color space",
    "Optional raw RGB24 raster with explicit source and target ICC profiles"};
constexpr std::array<std::string_view, 3> kImageColorProfileOutputs{
    "Bounded profile-header and tag-table findings with supported transform form",
    "Optional converted raw RGB24 raster using the explicitly supplied profile pair",
    "Transform limits and explicit absence of image-container/profile embedding preservation"};
constexpr std::array<std::string_view, 3> kImagePrintPreflightOutputs{
    "Physical print size derived from metadata DPI and effective PPI derived from requested dimensions",
    "Required pixel dimensions, maximum print size, and explicit upscaling requirement",
    "No resampling-quality claim; image pixels are not opened or modified"};
constexpr std::array<std::string_view, 3> kUniversalCodeReaderInputs{
    "Explicitly selected PNG, JPEG, BMP, TIFF, WebP image, or PDF file, or pixels supplied by a caller",
    "Optional multiple image and PDF paths for bounded batch scanning",
    "PDF pages are rendered locally by the isolated PDFium helper when it is installed"};
constexpr std::array<std::string_view, 2> kUniversalCodeReaderOutputs{
    "Multiple barcode detections with symbology, raw payload bytes, geometry, and decoder metadata",
    "Optional privacy-explicit text, URI, Wi-Fi, contact-card, or GS1 interpretation"};
constexpr std::array<DependencyDescriptor, 2> kUniversalCodeReaderDependencies{{
    {"ZXing-C++", false}, {"PDFium helper worker", true}}};
constexpr std::array<std::string_view, 2> kQrBarcodeBuilderInputs{
    "Typed text, URL, vCard contact, Wi-Fi configuration, UTC event, or product identifier",
    "A bounded JSON batch manifest with per-item symbology and correction level"};
constexpr std::array<std::string_view, 3> kQrBarcodeBuilderOutputs{
    "Locally decode-verified QR, Code 128, EAN-13, or UPC-A raster artifact",
    "Payload-free SVG for a single code or a printable SVG sheet for a batch",
    "Batch counts, resource bounds, and per-artifact decode verification status"};
constexpr std::array<DependencyDescriptor, 1> kQrBarcodeBuilderDependencies{{{"ZXing-C++", false}}};
constexpr std::array<std::string_view, 1> kScrollStitcherInputs{
    "Explicitly selected overlapping raster captures or frames supplied by a platform capture provider"};
constexpr std::array<std::string_view, 2> kScrollStitcherOutputs{
    "Aligned long image with overlap, seam, confidence, duplicate-section, and review findings",
    "Bounded PDF page-slice plan for a host PDF encoder"};
constexpr std::array<DependencyDescriptor, 1> kScrollStitcherDependencies{{{"FFmpeg raster decoder", false}}};
constexpr std::array<std::string_view, 1> kDocumentPhotoRectifierInputs{
    "Explicitly selected PNG, JPEG, BMP, TIFF, or WebP image and user-selected document corners"};
constexpr std::array<std::string_view, 2> kDocumentPhotoRectifierOutputs{
    "Perspective-corrected, oriented, optionally illumination-normalized RGB preview",
    "Review metadata describing selected corners, output dimensions, and applied cleanup"};
constexpr std::array<DependencyDescriptor, 1> kDocumentPhotoRectifierDependencies{{{"FFmpeg raster decoder", false}}};
constexpr std::array<std::string_view, 2> kScreenTableInputs{
    "Explicitly selected PNG, JPEG, BMP, TIFF, or WebP screenshot and selected table crop",
    "Optional caller-configured local OCR callback"};
constexpr std::array<std::string_view, 3> kScreenTableOutputs{
    "Editable cell matrix with pixel locations, typed-value suggestions, and review-only merge hints",
    "Bounded CSV, TSV, or JSON export",
    "OCR coverage and boundary-detection findings"};
constexpr std::array<DependencyDescriptor, 2> kScreenTableDependencies{{
    {"FFmpeg raster decoder", false}, {"Tesseract local OCR worker", true}}};
constexpr std::array<std::string_view, 1> kScanDeskewerInputs{
    "Explicitly selected PNG, JPEG, BMP, TIFF, or WebP scan images in caller-specified order"};
constexpr std::array<std::string_view, 3> kScanDeskewerOutputs{
    "RGBA preview images with quarter-turn, deskew, and optional scan-background cleanup",
    "Per-page blank, margin, boundary, and confidence findings",
    "Review-only suggested page order; source order is preserved"};
constexpr std::array<DependencyDescriptor, 1> kScanDeskewerDependencies{{{"FFmpeg raster decoder", false}}};
constexpr std::array<std::string_view, 2> kShareCheckInputs{
    "Caller-extracted text, metadata, and parser-derived document structure for selected files",
    "Optional explicitly decoded RGB24 images and caller-configured local analysis callback"};
constexpr std::array<std::string_view, 2> kShareCheckOutputs{
    "Category-only sensitive-content findings with opaque review IDs and source offsets",
    "Per-file inspection coverage and explicit review dispositions"};
constexpr std::array<std::string_view, 2> kVisualDifferenceInputs{
    "Two explicitly selected PNG, JPEG, BMP, TIFF, or WebP images",
    "Identity alignment, bounded translation estimation, or caller-supplied affine mapping"};
constexpr std::array<std::string_view, 3> kVisualDifferenceOutputs{
    "Pixel difference heatmap or aligned overlay preview",
    "Coverage, alignment confidence, global pixel metrics, and a bounded region grid",
    "Review metadata that does not claim semantic or structural equivalence"};
constexpr std::array<DependencyDescriptor, 1> kVisualDifferenceDependencies{{{"FFmpeg raster decoder", false}}};
constexpr std::array<std::string_view, 2> kPdfRedactionVerifierInputs{
    "Caller-selected sensitive literals with non-sensitive opaque IDs",
    "Declared extracted-text, hidden-text, rendered-page OCR, metadata, annotation, attachment, and content-stream evidence"};
constexpr std::array<std::string_view, 3> kPdfRedactionVerifierOutputs{
    "Sensitive-match findings that never echo target values or evidence content",
    "Per-surface and page-level coverage gaps with incomplete/unsupported status",
    "Explicitly limited no-match statement that does not claim redaction is proven"};
constexpr std::array<std::string_view, 2> kPdfTargetOptimizerInputs{
    "A bounded JSON manifest of page/image byte facts, protection choices, and measured compression candidates",
    "A target maximum output size in bytes"};
constexpr std::array<std::string_view, 2> kPdfTargetOptimizerOutputs{
    "A deterministic image-candidate plan that keeps protected, vector, and font content unchanged",
    "Target feasibility, estimated sizes, and quality cost without claiming a PDF was written"};
constexpr std::array<std::string_view, 2> kUploadDoctorInputs{
    "A user-defined upload profile and caller-supplied format-aware file observations",
    "Optional corrected-copy candidates checked by an independent caller-provided verifier"};
constexpr std::array<std::string_view, 2> kUploadDoctorOutputs{
    "Profile issues and unavailable inspection facts with explicit severity and recommendations",
    "Corrected-copy proposals only after exact bytes pass independent profile verification"};
constexpr std::array<std::string_view, 2> kSearchablePdfInputs{
    "An explicitly selected PDF, complete local page geometry, and OCR blocks with language and confidence",
    "A distinct local PDF writer and independent output verifier"};
constexpr std::array<std::string_view, 2> kSearchablePdfOutputs{
    "A new searchable PDF only after structural, searchable-text, geometry, and visual-preservation verification",
    "Page and OCR coverage metrics without copying OCR text into diagnostics"};
constexpr std::array<DependencyDescriptor, 2> kSearchablePdfDependencies{{
    {"PDFium pinned SDK", false}, {"Tesseract local OCR", true}}};
constexpr std::array<std::string_view, 2> kTableRescueInputs{
    "Caller-extracted PDF table cells or local OCR/boundary evidence from a scan or screenshot",
    "Optional reviewed cell, header, and numeric-convention corrections"};
constexpr std::array<std::string_view, 2> kTableRescueOutputs{
    "Ranked editable table candidates with source geometry, structural confidence, and uncertainty findings",
    "Bounded CSV, TSV, or JSON export that preserves source cell text and numeric formatting"};
constexpr std::array<std::string_view, 1> kPdfStructureInputs{
    "An explicitly selected bounded PDF file"};
constexpr std::array<std::string_view, 2> kPdfStructureOutputs{
    "qpdf-backed trailer, cross-reference, object, reference, version, and stream-length findings",
    "Optional new repair candidate only after a separate recovery-disabled parse succeeds"};
constexpr std::array<DependencyDescriptor, 1> kPdfStructureDependencies{{{"qpdf", false}}};
constexpr std::array<std::string_view, 2> kPdfGeometryInputs{
    "Caller-resolved PDF page boxes, rotation, UserUnit, and source digest",
    "Preserve-size, common-canvas, or explicit-canvas normalization policy"};
constexpr std::array<std::string_view, 2> kPdfGeometryOutputs{
    "Bounded per-page affine geometry plans with box and mixed-page findings",
    "Separate writer-evidence verification against reopened page geometry"};
constexpr std::array<std::string_view, 1> kPdfFontInputs{"An explicitly selected bounded PDF file"};
constexpr std::array<std::string_view, 2> kPdfFontOutputs{
    "Page and nested Form XObject font-resource inventory with embedding-reference evidence",
    "ToUnicode stream presence and substitution-risk findings; glyph coverage is explicitly unavailable"};
constexpr std::array<DependencyDescriptor, 1> kPdfFontDependencies{{{"qpdf", false}}};
constexpr std::array<std::string_view, 1> kPdfFormInputs{"An explicitly selected bounded PDF file"};
constexpr std::array<std::string_view, 2> kPdfFormOutputs{
    "AcroForm fields, widget appearances, page annotations, actions, and simple link findings",
    "Bounded coverage and unknown states without executing actions or checking external destinations"};
constexpr std::array<DependencyDescriptor, 1> kPdfFormDependencies{{{"qpdf", false}}};
constexpr std::array<std::string_view, 2> kPdfSubmissionInputs{
    "An explicitly selected bounded PDF and a caller-authored submission profile",
    "Optional image-to-page placement evidence with stable PDF object references"};
constexpr std::array<std::string_view, 3> kPdfSubmissionOutputs{
    "Page count, geometry, orientation, PDF version, metadata, image, font, and signature findings",
    "Profile-based readiness with explicit incomplete and unavailable evidence",
    "No PDF/A or cryptographic signature-validity claim without independent validators"};
constexpr std::array<DependencyDescriptor, 1> kPdfSubmissionDependencies{{{"qpdf", false}}};
constexpr std::array<std::string_view, 2> kBatchActionInputs{
    "Explicitly selected input files, registered operation identifiers, typed options, and resource keys",
    "Queue concurrency and bounded retry policy"};
constexpr std::array<std::string_view, 2> kBatchActionOutputs{
    "Ordered per-item progress, cancellation, retry, and isolated failure states",
    "Stable-order output manifest using executor-reported artifact metadata"};
constexpr std::array<std::string_view, 2> kTruePdfRedactionInputs{
    "An explicitly selected PDF, exact caller-verified text/object/region selections, and complete source facts",
    "A local secure writer and distinct verifier covering every supported output surface"};
constexpr std::array<std::string_view, 2> kTruePdfRedactionOutputs{
    "A new PDF only after exact-source selection removal, rebuilt content, zero residuals, and complete coverage verify",
    "Explicit signature invalidation and permission/decryption limitations without modifying the source"};
constexpr std::array<DependencyDescriptor, 2> kTruePdfRedactionDependencies{{
    {"PDFium pinned SDK", false}, {"qpdf", false}}};
constexpr std::array<std::string_view, 2> kVisualDuplicateInputs{
    "Explicitly selected PNG, JPEG, BMP, TIFF, or WebP images decoded to RGB24",
    "Bounded pair-comparison and likely-match thresholds"};
constexpr std::array<std::string_view, 3> kVisualDuplicateOutputs{
    "Reviewable image fingerprints with sampling and uncertainty metadata",
    "Likely and uncertain visual-similarity candidates with examined transformations",
    "Connected review clusters built only from likely candidate links"};
constexpr std::array<DependencyDescriptor, 1> kVisualDuplicateDependencies{{{"FFmpeg raster decoder", false}}};
constexpr std::array<std::string_view, 1> kEmailAuthenticationInputs{
    "Explicitly selected RFC 5322 message or header text"};
constexpr std::array<std::string_view, 2> kEmailAuthenticationOutputs{
    "Reported SPF/DKIM/DMARC claims, domain-alignment candidates, and Received host summaries",
    "Privacy-limited findings that distinguish supplied claims from independent verification"};
constexpr std::array<std::string_view, 1> kEmailAttachmentInputs{
    "Explicitly selected EML messages and line-delimited MBOX mailboxes"};
constexpr std::array<std::string_view, 2> kEmailAttachmentOutputs{
    "Safely named, no-overwrite attachment files with SHA-256 integrity checks",
    "Versioned manifest with duplicate references and source-message locations"};
constexpr std::array<std::string_view, 1> kVcfContactRepairInputs{
    "Explicitly selected bounded vCard 2.1, 3.0, or 4.0 file in a supported encoding"};
constexpr std::array<std::string_view, 2> kVcfContactRepairOutputs{
    "Value-free contact structure, encoding, normalization, and duplicate findings",
    "Review-only canonical vCard and conflict-aware merge previews containing contact data"};
constexpr std::array<DependencyDescriptor, 1> kVcfContactRepairDependencies{{{"ICU", false}}};
constexpr std::array<std::string_view, 1> kIcsCalendarInputs{
    "Explicitly selected iCalendar (.ics) file encoded as UTF-8, BOM-marked UTF-16, or an explicit ICU encoding"};
constexpr std::array<std::string_view, 2> kIcsCalendarOutputs{
    "Bounded event, duplicate, timestamp, recurrence, and timezone findings",
    "Review-only UTF-8 preview with normalized line endings and legal folding while preserving calendar content"};
constexpr std::array<DependencyDescriptor, 1> kIcsCalendarDependencies{{{"ICU", false}}};
constexpr std::array<std::string_view, 2> kFilenamePortabilityOutputs{
    "Deterministic NFC-normalized portable path proposals",
    "Collision, reserved-name, invalid-character, and extension-preservation reasons"};
constexpr std::array<std::string_view, 2> kExactDuplicateOutputs{
    "Reviewable duplicate groups with SHA-256 evidence and byte-for-byte confirmation",
    "Escaped relative paths and bounded aggregate scan/read statistics"};
constexpr std::array<std::string_view, 2> kFolderSnapshotInputs{
    "Explicitly selected local directory tree",
    "Optional existing versioned folder snapshot manifest"};
constexpr std::array<std::string_view, 2> kFolderSnapshotOutputs{
    "Deterministic inventory of relative paths, types, sizes, and modification times",
    "Optional checksummed manifest and bounded snapshot comparison report"};
constexpr std::array<std::string_view, 2> kNearDuplicateInputs{
    "Explicitly selected local text, XML/XHTML, DOCX, ODT, PDF, or supported raster-image files",
    "Optional caller-configured local PDF text and OCR engines"};
constexpr std::array<std::string_view, 2> kNearDuplicateOutputs{
    "NFKC-normalized document fingerprints and bounded similarity scores",
    "Similar pairs and review groups with extraction statuses and truncation indicators"};
constexpr std::array<std::string_view, 1> kDnsTlsInputs{"Bare DNS hostname explicitly selected for network diagnosis"};
constexpr std::array<std::string_view, 3> kDnsTlsOutputs{
    "Bounded A, AAAA, CNAME, MX, and TXT answers with TTLs and query status",
    "TLS protocol, certificate chain, trust, hostname, expiry, and fingerprint report",
    "Private or reserved DNS address detection without connecting to those addresses"};
constexpr std::array<std::string_view, 1> kNaturalRewriteInputs{
    "UTF-8 text (argument, regular file, or stdin)"};
constexpr std::array<std::string_view, 22> kFileInputs{
    "PDF (.pdf)",
    "PNG (.png)",
    "JPEG (.jpg, .jpeg, .jpe)",
    "GIF (.gif)",
    "ZIP (.zip)",
    "ZIP-based documents (.docx, .xlsx, .pptx, .jar, .apk, .odt, .ods, .odp, .epub)",
    "GZIP (.gz, .tgz)",
    "7-Zip (.7z)",
    "RAR (.rar)",
    "ELF (.elf, .so, .o, .bin)",
    "SQLite (.sqlite, .sqlite3, .db)",
    "OLE compound files (.doc, .xls, .ppt, .msi, .msg)",
    "Mach-O (.macho, .dylib, .o)",
    "BMP (.bmp, .dib)",
    "TIFF (.tif, .tiff)",
    "WebAssembly (.wasm)",
    "Windows Cabinet (.cab)",
    "Windows icon (.ico)",
    "WebP (.webp)",
    "WAVE (.wav)",
    "AVI (.avi)",
    "MP4-family media (.mp4, .m4v, .mov, .3gp, .3g2)"};
constexpr std::array<std::string_view, 1> kDirectoryInputs{"Local directory tree"};
constexpr std::array<std::string_view, 2> kDiagnosticOutputs{"Human-readable report", "JSON report"};
constexpr std::array<std::string_view, 2> kTextCleanupOutputs{"Cleaned UTF-8 text", "JSON change summary"};
constexpr std::array<std::string_view, 2> kEmailThreadOutputs{
    "Cleaned email preview", "JSON removal summary with original line ranges"};
constexpr std::array<std::string_view, 2> kSecretScrubberOutputs{
    "Review-only redacted text preview", "JSON findings with byte ranges and categories"};
constexpr std::array<std::string_view, 2> kCsvRepairOutputs{"Row-level CSV diagnostics and source preview",
                                                            "JSON report with review-only row candidates"};
constexpr std::array<std::string_view, 2> kCsvLocaleOutputs{
    "Review-only row and cell normalization candidates",
    "JSON report with exact source preview and findings"};
constexpr std::array<std::string_view, 3> kStructuredDataOutputs{
    "Canonical formatting preview", "Precise parser validation locations", "Semantic comparison report"};
constexpr std::array<std::string_view, 2> kJsonlOutputs{"Independently recovered valid JSON records",
                                                        "JSON report with row-level repair findings"};
constexpr std::array<std::string_view, 3> kEncodingDoctorOutputs{
    "Encoding and line-ending diagnosis", "Review-only UTF-8 conversion preview",
    "Optional review-only mojibake repair candidate"};
constexpr std::array<std::string_view, 3> kNaturalRewriteOutputs{
    "Deterministic rewritten preview", "Writing analysis and suggestions", "JSON report"};
constexpr std::array<std::string_view, 2> kTerminologyInputs{"UTF-8 text (argument, regular file, or stdin)",
                                                             "User-defined JSON terminology glossary"};
constexpr std::array<std::string_view, 2> kTerminologyOutputs{"Reviewable terminology findings",
                                                              "JSON audit report"};
constexpr std::array<std::string_view, 2> kTextCompareInputs{
    "Original and revised UTF-8 text or regular files",
    "Optional common base plus local and incoming revisions"};
constexpr std::array<std::string_view, 3> kTextCompareOutputs{
    "Word, sentence, or paragraph change report", "Selective merge preview", "Three-way conflict report"};
constexpr std::array<std::string_view, 2> kCitationInputs{"UTF-8 document text",
                                                          "Bibliography or references section"};
constexpr std::array<std::string_view, 3> kCitationOutputs{
    "Citation and bibliography findings", "DOI structure and reference-field report",
    "Optional DOI-resolution and URL-accessibility results"};
constexpr std::array<std::string_view, 1> kMarkdownInputs{
    "UTF-8 Markdown text (argument, regular file, or stdin)"};
constexpr std::array<std::string_view, 2> kMarkdownOutputs{"Repaired Markdown preview",
                                                           "Line-based lint findings"};
constexpr std::array<PlatformSupport, 1> kWindowsPlatform{PlatformSupport::windows};
constexpr std::array<PlatformSupport, 3> kAllPlatforms{PlatformSupport::windows, PlatformSupport::macos,
                                                       PlatformSupport::linux};
constexpr std::array<PermissionRequirement, 1> kReadLocalFiles{PermissionRequirement::read_local_files};
constexpr std::array<PermissionRequirement, 2> kCitationPermissions{PermissionRequirement::read_local_files,
                                                                    PermissionRequirement::network_access};
constexpr std::array<PermissionRequirement, 2> kLinkRescuePermissions{PermissionRequirement::read_local_files,
                                                                      PermissionRequirement::network_access};
constexpr std::array<PermissionRequirement, 1> kNetworkAccess{PermissionRequirement::network_access};
constexpr std::array<PermissionRequirement, 2> kHarSanitizerPermissions{
    PermissionRequirement::read_local_files, PermissionRequirement::write_local_files};
constexpr std::array<PermissionRequirement, 2> kArchiveInspectorPermissions{
    PermissionRequirement::read_local_files, PermissionRequirement::write_local_files};
constexpr std::array<DependencyDescriptor, 1> kArchiveInspectorDependencies{{{"libarchive", false}}};
constexpr std::array<DependencyDescriptor, 2> kArchiveSafetyDependencies{
    {{"libarchive", false}, {"ICU", false}}};
constexpr std::array<PermissionRequirement, 2> kReadWriteLocalFiles{
    PermissionRequirement::read_local_files, PermissionRequirement::write_local_files};
constexpr std::array<PermissionRequirement, 3> kLocalNetworkDropPermissions{
    PermissionRequirement::read_local_files, PermissionRequirement::write_local_files,
    PermissionRequirement::network_access};
constexpr std::array<DependencyDescriptor, 2> kVerifiedSplitterDependencies{
    {{"OpenSSL", false}, {"nlohmann/json", false}}};
constexpr std::array<DependencyDescriptor, 3> kDnsTlsDependencies{
    {{"c-ares", false}, {"libcurl (OpenSSL backend)", false}, {"OpenSSL", false}}};
constexpr std::array<DependencyDescriptor, 2> kLocalNetworkDropDependencies{
    {{"OpenSSL", false}, {"native TCP sockets", false}}};
constexpr std::array<DependencyDescriptor, 1> kFilenamePortabilityDependencies{{{"ICU", false}}};
constexpr std::array<DependencyDescriptor, 1> kExactDuplicateDependencies{{{"OpenSSL", false}}};
constexpr std::array<DependencyDescriptor, 2> kFolderSnapshotDependencies{
    {{"OpenSSL", false}, {"nlohmann/json", false}}};
constexpr std::array<DependencyDescriptor, 3> kNearDuplicateDependencies{
    {{"ICU", false}, {"libarchive", false}, {"pugixml", false}}};
constexpr std::array<std::string_view, 2> kSubmissionValidatorInputs{
    "Explicitly selected local package directory", "Caller-authored UTF-8 JSON file requirements"};
constexpr std::array<std::string_view, 2> kSubmissionValidatorOutputs{
    "Missing-file, name, format, size, and document-preflight findings",
    "Readiness report with explicit unavailable checks and scan-limit state"};
constexpr std::array<DependencyDescriptor, 1> kSubmissionValidatorDependencies{{{"ICU", false}}};

constexpr Capability make_capability(
    std::string_view identifier, std::string_view name, CapabilityCategory category,
    std::string_view description, std::string_view keywords, std::string_view documentation_reference,
    ImplementationState state = ImplementationState::not_started,
    std::span<const std::string_view> inputs = {}, std::span<const std::string_view> outputs = {},
    std::span<const PlatformSupport> platforms = {}, std::span<const PermissionRequirement> permissions = {},
    std::span<const DependencyDescriptor> dependencies = {}, bool batch = false, bool preview = false,
    bool cancellation = false, Reversibility reversibility = Reversibility::unknown,
    bool metadata_complete = false) {
    return Capability{CapabilityDescriptor{identifier, name, category, description, keywords, inputs, outputs,
                                           platforms, permissions, dependencies, batch, preview, cancellation,
                                           reversibility, documentation_reference, state, metadata_complete}};
}

constexpr std::array<Capability, 100> kCapabilities{{
    make_capability("nudglet.capability.001", "Universal Code Reader", CapabilityCategory::screen_and_visual,
                    "Decode multiple QR codes and supported barcodes from selected raster images, PDF pages, or caller-supplied pixels.",
                    "qr barcode decode multi-code batch PDF GS1 wifi contact URL screenshot EAN UPC Code128 DataMatrix Aztec",
                    "FULL_PLAN.md §1", ImplementationState::in_progress, kUniversalCodeReaderInputs,
                    kUniversalCodeReaderOutputs, kAllPlatforms, kReadLocalFiles, kUniversalCodeReaderDependencies,
                    true, true, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.002", "QR & Barcode Payload Builder",
                    CapabilityCategory::screen_and_visual,
                    "Generate locally verified QR and supported product barcodes with vector and printable exports.",
                    "qr barcode generate payload builder batch wifi vCard calendar event URL SVG printable EAN UPC Code128",
                    "FULL_PLAN.md §2", ImplementationState::in_progress, kQrBarcodeBuilderInputs,
                    kQrBarcodeBuilderOutputs, kAllPlatforms, {}, kQrBarcodeBuilderDependencies,
                    true, true, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.003", "Screen-to-Table Extractor",
                    CapabilityCategory::screen_and_visual,
                    "Turn a selected screenshot table into editable structured data with optional local OCR.",
                    "screen capture table OCR CSV TSV JSON spreadsheet extraction", "FULL_PLAN.md §3",
                    ImplementationState::in_progress, kScreenTableInputs, kScreenTableOutputs,
                    kAllPlatforms, kReadLocalFiles, kScreenTableDependencies, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.004", "Scrolling Capture Stitcher",
                    CapabilityCategory::screen_and_visual,
                    "Join overlapping captures into a continuous image and prepare bounded PDF page slices.",
                    "scroll screenshot stitch overlap seam duplicate", "FULL_PLAN.md §4",
                    ImplementationState::in_progress, kScrollStitcherInputs, kScrollStitcherOutputs,
                    kAllPlatforms, kReadLocalFiles, kScrollStitcherDependencies, true, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.005", "Scan Batch Deskewer", CapabilityCategory::screen_and_visual,
                    "Preview bounded scan batches with orientation, deskew, boundary, and margin analysis.",
                    "scan rotate deskew batch page order boundary margin blank cleanup", "FULL_PLAN.md §5",
                    ImplementationState::in_progress, kScanDeskewerInputs, kScanDeskewerOutputs,
                    kAllPlatforms, kReadLocalFiles, kScanDeskewerDependencies, true, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.006", "Document Photo Rectifier",
                    CapabilityCategory::screen_and_visual,
                    "Correct selected document-photo perspective and orientation with optional illumination cleanup.",
                    "document photo perspective keystone rectify shadow crop", "FULL_PLAN.md §6",
                    ImplementationState::in_progress, kDocumentPhotoRectifierInputs,
                    kDocumentPhotoRectifierOutputs, kAllPlatforms, kReadLocalFiles,
                    kDocumentPhotoRectifierDependencies, false, true, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.007", "Share Check", CapabilityCategory::screen_and_visual,
                    "Review caller-extracted document content and structure for sensitive disclosure risks.",
                    "privacy disclosure sensitive metadata comments address email phone credentials API key QR face OCR",
                    "FULL_PLAN.md §7", ImplementationState::in_progress, kShareCheckInputs,
                    kShareCheckOutputs, kAllPlatforms, kReadLocalFiles, {}, true, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.008", "Redaction Verifier", CapabilityCategory::screen_and_visual,
                    "Search declared PDF extraction evidence and report sensitive matches and coverage gaps.",
                    "redaction verify PDF hidden text OCR metadata attachments annotations content streams",
                    "FULL_PLAN.md §8", ImplementationState::in_progress, kPdfRedactionVerifierInputs,
                    kPdfRedactionVerifierOutputs, kAllPlatforms, kReadLocalFiles, {}, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.009", "Visual Difference & Alignment",
                    CapabilityCategory::screen_and_visual,
                    "Align two decoded images and report exact pixel differences with reviewable previews.",
                    "image compare diff align heatmap overlay pixel regression", "FULL_PLAN.md §9",
                    ImplementationState::in_progress, kVisualDifferenceInputs, kVisualDifferenceOutputs,
                    kAllPlatforms, kReadLocalFiles, kVisualDifferenceDependencies, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.010", "Visual Duplicate Clusterer",
                    CapabilityCategory::screen_and_visual,
                    "Group likely visually similar images into reviewable, uncertainty-labeled clusters.",
                    "image duplicate similarity visual hash perceptual review", "FULL_PLAN.md §10",
                    ImplementationState::in_progress, kVisualDuplicateInputs, kVisualDuplicateOutputs,
                    kAllPlatforms, kReadLocalFiles, kVisualDuplicateDependencies, true, true, true,
                    Reversibility::read_only, true),

    make_capability("nudglet.capability.011", "Upload Doctor", CapabilityCategory::pdf_and_documents,
                    "Check documents and images for common upload and submission problems.",
                    "upload preflight document portal extension size pages encryption fonts signatures metadata",
                    "FULL_PLAN.md §11", ImplementationState::in_progress, kUploadDoctorInputs,
                    kUploadDoctorOutputs, kAllPlatforms, kReadLocalFiles, {}, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.012", "Keep This Page Sharp", CapabilityCategory::pdf_and_documents,
                    "Plan PDF size reduction while preserving protected pages, vector content, and fonts.",
                    "PDF compress target bytes protected pages images vector fonts size optimize",
                    "FULL_PLAN.md §12", ImplementationState::in_progress, kPdfTargetOptimizerInputs,
                    kPdfTargetOptimizerOutputs, kAllPlatforms, kReadLocalFiles, {}, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.013", "Table Rescue", CapabilityCategory::pdf_and_documents,
                    "Review and correct bounded PDF or OCR table evidence before structured export.",
                    "extract table PDF spreadsheet OCR scan screenshot headers numeric locale cells",
                    "FULL_PLAN.md §13", ImplementationState::in_progress, kTableRescueInputs,
                    kTableRescueOutputs, kAllPlatforms, kReadWriteLocalFiles, {}, false, true, true,
                    Reversibility::reversible, true),
    make_capability("nudglet.capability.014", "PDF Structure Doctor", CapabilityCategory::pdf_and_documents,
                    "Inspect PDF structure and prepare a separately verified conservative repair candidate.",
                    "PDF inspect structure repair cross-reference xref stream trailer objects", "FULL_PLAN.md §14",
                    ImplementationState::in_progress, kPdfStructureInputs, kPdfStructureOutputs,
                    kAllPlatforms, kReadWriteLocalFiles, kPdfStructureDependencies, false, true, true,
                    Reversibility::reversible, true),
    make_capability("nudglet.capability.015", "Searchable PDF Maker", CapabilityCategory::pdf_and_documents,
                    "Create a searchable PDF after independent text-layer and visual-preservation verification.",
                    "PDF OCR searchable scanned language confidence layout text layer",
                    "FULL_PLAN.md §15", ImplementationState::in_progress, kSearchablePdfInputs,
                    kSearchablePdfOutputs, kAllPlatforms, kReadWriteLocalFiles, kSearchablePdfDependencies,
                    false, true, true, Reversibility::reversible, true),
    make_capability("nudglet.capability.016", "True PDF Redaction", CapabilityCategory::pdf_and_documents,
                    "Remove selected PDF content only when an independent verifier proves complete sanitization.",
                    "PDF secure redact permanently remove text image annotation metadata attachment hidden content",
                    "FULL_PLAN.md §16", ImplementationState::in_progress, kTruePdfRedactionInputs,
                    kTruePdfRedactionOutputs, kAllPlatforms, kReadWriteLocalFiles,
                    kTruePdfRedactionDependencies, false, true, true, Reversibility::irreversible, true),
    make_capability("nudglet.capability.017", "PDF Geometry Normalizer",
                    CapabilityCategory::pdf_and_documents,
                    "Plan normalized PDF page geometry and verify separate writer evidence.",
                    "PDF page size rotate geometry boxes normalize affine canvas", "FULL_PLAN.md §17",
                    ImplementationState::in_progress, kPdfGeometryInputs, kPdfGeometryOutputs,
                    kAllPlatforms, kReadLocalFiles, {}, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.018", "PDF Font & Glyph Auditor",
                    CapabilityCategory::pdf_and_documents,
                    "Inspect PDF font resources, embedding references, and Unicode-map presence; report unavailable glyph checks.",
                    "PDF fonts glyph embed substitution ToUnicode CMap", "FULL_PLAN.md §18",
                    ImplementationState::in_progress, kPdfFontInputs, kPdfFontOutputs, kAllPlatforms,
                    kReadLocalFiles, kPdfFontDependencies, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.019", "PDF Form & Annotation Integrity Doctor",
                    CapabilityCategory::pdf_and_documents,
                    "Inspect PDF form fields, widget appearances, annotations, actions, and local link structures.",
                    "PDF forms annotations AcroForm widgets actions appearance integrity", "FULL_PLAN.md §19",
                    ImplementationState::in_progress, kPdfFormInputs, kPdfFormOutputs, kAllPlatforms,
                    kReadLocalFiles, kPdfFormDependencies, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.020", "PDF Submission Preflight",
                    CapabilityCategory::pdf_and_documents,
                    "Check a PDF package against submission requirements before delivery.",
                    "PDF submission validate page size dimensions orientation count file size fonts image DPI color PDF version metadata signature",
                    "FULL_PLAN.md §20", ImplementationState::in_progress, kPdfSubmissionInputs,
                    kPdfSubmissionOutputs, kAllPlatforms, kReadLocalFiles, kPdfSubmissionDependencies,
                    false, true, true, Reversibility::read_only, true),

    make_capability("nudglet.capability.021", "Image Metadata & Privacy Auditor",
                    CapabilityCategory::image_integrity,
                    "Inspect image metadata and flag privacy-sensitive fields.",
                    "image EXIF metadata privacy JPEG PNG XMP IPTC GPS camera serial device timestamps comments",
                    "FULL_PLAN.md §21", ImplementationState::in_progress, kImageMetadataAuditorInputs,
                    kImageMetadataAuditorOutputs, kAllPlatforms, kReadLocalFiles,
                    {}, true, true, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.022", "Watermark Studio", CapabilityCategory::image_integrity,
                    "Add visible text or image watermarks to new raster image or raster PDF outputs.",
                    "image PNG PDF watermark text image mark placement opacity rotation", "FULL_PLAN.md §22",
                    ImplementationState::in_progress, kWatermarkStudioInputs, kWatermarkStudioOutputs,
                    kAllPlatforms, kReadWriteLocalFiles, kWatermarkStudioDependencies, true, true, true,
                    Reversibility::reversible, true),
    make_capability("nudglet.capability.023", "Authorized Visible Watermark Cleanup",
                    CapabilityCategory::image_integrity,
                    "Review and reconstruct explicitly masked visible marks in content the user is authorized to edit.",
                    "watermark cleanup authorized manual mask inpainting texture reconstruction preview",
                    "FULL_PLAN.md §23", ImplementationState::in_progress,
                    kAuthorizedWatermarkCleanupInputs, kAuthorizedWatermarkCleanupOutputs,
                    kAllPlatforms, kReadWriteLocalFiles, kAuthorizedWatermarkCleanupDependencies,
                    false, true, true, Reversibility::reversible, true),
    make_capability("nudglet.capability.024", "AI Provenance Inspector", CapabilityCategory::image_integrity,
                    "Inspect available image provenance metadata without inferring image origin from missing claims.",
                    "AI image provenance metadata C2PA Content Credentials signatures editing history generation tool",
                    "FULL_PLAN.md §24", ImplementationState::in_progress, kAiProvenanceInputs,
                    kAiProvenanceOutputs, kAllPlatforms, kReadLocalFiles, {}, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.025", "Image Color Profile Doctor",
                    CapabilityCategory::image_integrity,
                    "Inspect bounded ICC profiles and convert explicitly profiled RGB24 rasters where supported.",
                    "image ICC color profile color space transform matrix TRC RGB XYZ color management",
                    "FULL_PLAN.md §25", ImplementationState::in_progress, kImageColorProfileInputs,
                    kImageColorProfileOutputs, kAllPlatforms, kReadWriteLocalFiles, {}, false, false, true,
                    Reversibility::reversible, true),
    make_capability("nudglet.capability.026", "Alpha Edge & Halo Repair", CapabilityCategory::image_integrity,
                    "Inspect transparent image edges and create reviewable halo and fringe repair candidates.",
                    "image alpha transparency halo matte fringe premultiplied edge repair preview",
                    "FULL_PLAN.md §26", ImplementationState::in_progress, kAlphaEdgeInputs,
                    kAlphaEdgeOutputs, kAllPlatforms, kReadWriteLocalFiles, kAlphaEdgeDependencies,
                    false, true, true, Reversibility::reversible, true),
    make_capability("nudglet.capability.027", "Image Format Compatibility Doctor",
                    CapabilityCategory::image_integrity,
                    "Check image formats and encoding choices for destination compatibility.",
                    "image convert format compatibility JPEG PNG WebP TIFF GIF SVG HEIF HEIC AVIF",
                    "FULL_PLAN.md §27", ImplementationState::in_progress,
                    kImageFormatCompatibilityInputs, kImageFormatCompatibilityOutputs, kAllPlatforms,
                    kReadLocalFiles, kImageFormatCompatibilityDependencies, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.028", "Animated Image Integrity Doctor",
                    CapabilityCategory::image_integrity,
                    "Inspect animation frames, timing, and container integrity.", "GIF APNG animation frames",
                    "FULL_PLAN.md §28", ImplementationState::in_progress,
                    kAnimatedImageIntegrityInputs, kAnimatedImageIntegrityOutputs, kAllPlatforms,
                    kReadLocalFiles, kAnimatedImageIntegrityDependencies, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.029", "EXIF Timestamp & Timezone Corrector",
                    CapabilityCategory::image_integrity,
                    "Preview and correct bounded JPEG EXIF timestamps using explicit timezone and clock adjustments.",
                    "EXIF JPEG photo timestamp timezone UTC offset daylight-saving camera drift date correction reversible",
                    "FULL_PLAN.md §29", ImplementationState::in_progress,
                    kExifTimestampCorrectorInputs, kExifTimestampCorrectorOutputs, kAllPlatforms,
                    kReadWriteLocalFiles, kExifTimestampCorrectorDependencies, true, true, true,
                    Reversibility::reversible, true),
    make_capability("nudglet.capability.030", "Image Print-Size Preflight",
                    CapabilityCategory::image_integrity,
                    "Calculate effective print resolution from pixel dimensions and separate DPI metadata.",
                    "image DPI print resolution PPI print size upscaling pixels", "FULL_PLAN.md §30",
                    ImplementationState::in_progress, kImagePrintPreflightInputs,
                    kImagePrintPreflightOutputs, kAllPlatforms, {}, {}, false, true, true,
                    Reversibility::read_only, true),

    make_capability("nudglet.capability.031", "Unicode Detective", CapabilityCategory::text_and_writing,
                    "Find unusual Unicode characters and check NFC and NFKC normalization.",
                    "Unicode zero-width bidi confusable", "FULL_PLAN.md §31",
                    ImplementationState::in_progress, kTextInputs, kDiagnosticOutputs, kWindowsPlatform,
                    kReadLocalFiles, {}, false, false, false, Reversibility::read_only, true),
    make_capability("nudglet.capability.032", "Text Cleanup", CapabilityCategory::text_and_writing,
                    "Clean line breaks, repeated spaces, quote style, lists, copy artifacts, and adjacent "
                    "duplicate lines.",
                    "text whitespace cleanup paragraphs lists quotes duplicate lines", "FULL_PLAN.md §32",
                    ImplementationState::in_progress, kTextCleanupInputs, kTextCleanupOutputs,
                    kWindowsPlatform, kReadLocalFiles, {}, false, false, false, Reversibility::read_only,
                    true),
    make_capability(
        "nudglet.capability.033", "Natural Rewrite / AI Humanizer", CapabilityCategory::text_and_writing,
        "Analyze repetition, sentence length, and readability, with deterministic clarity suggestions.",
        "rewrite humanize sentence length readability repetition style", "FULL_PLAN.md §33",
        ImplementationState::in_progress, kNaturalRewriteInputs, kNaturalRewriteOutputs, kWindowsPlatform,
        kReadLocalFiles, {}, false, true, false, Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.034", "Terminology Consistency Auditor", CapabilityCategory::text_and_writing,
        "Audit text against a user-defined glossary for inconsistent terms, capitalization, and "
        "undefined abbreviations.",
        "terminology glossary consistency abbreviation spelling capitalization", "FULL_PLAN.md §34",
        ImplementationState::in_progress, kTerminologyInputs, kTerminologyOutputs, kWindowsPlatform,
        kReadLocalFiles, {}, false, false, false, Reversibility::read_only, true),
    make_capability("nudglet.capability.035", "Text Compare & Merge", CapabilityCategory::text_and_writing,
                    "Compare text at word, sentence, or paragraph granularity; group changes, preview "
                    "selected acceptance, and report three-way conflicts.",
                    "text diff compare merge patch conflict versions", "FULL_PLAN.md §35",
                    ImplementationState::in_progress, kTextCompareInputs, kTextCompareOutputs,
                    kWindowsPlatform, kReadLocalFiles, {}, false, true, true, Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.036", "Citation & DOI Auditor", CapabilityCategory::text_and_writing,
        "Check citation and bibliography correspondence, duplicates, DOI structure, and reference fields.",
        "citation DOI reference bibliography APA numeric author year", "FULL_PLAN.md §36",
        ImplementationState::in_progress, kCitationInputs, kCitationOutputs, kWindowsPlatform,
        kCitationPermissions, {}, false, false, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.037", "Markdown Repair & Linter",
                    CapabilityCategory::text_and_writing,
                    "Repair common Markdown formatting issues and report lint findings.",
                    "Markdown lint format tables headings fences front matter", "FULL_PLAN.md §37",
                    ImplementationState::in_progress, kMarkdownInputs, kMarkdownOutputs, kWindowsPlatform,
                    kReadLocalFiles, {}, false, true, true, Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.038", "Markdown Asset & Link Auditor", CapabilityCategory::text_and_writing,
        "Check Markdown projects for broken links, missing anchors, and unused image assets.",
        "Markdown documentation images links anchors capitalization duplicate assets", "FULL_PLAN.md §38",
        ImplementationState::in_progress, kDirectoryInputs, kDiagnosticOutputs, kWindowsPlatform,
        kReadLocalFiles, {}, true, false, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.039", "Email Thread Cleaner", CapabilityCategory::text_and_writing,
                    "Remove recognizable quoted history, signatures, forwarding headers, duplicate footers, "
                    "and mailing-list "
                    "boilerplate from copied email text while preserving the newest message as a preview.",
                    "email thread quote signature forwarding header mailing list footer cleanup",
                    "FULL_PLAN.md §39", ImplementationState::in_progress, kEmailThreadInputs,
                    kEmailThreadOutputs, kWindowsPlatform, kReadLocalFiles, {}, false, true, true,
                    Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.040", "Text & Document Secret Scrubber", CapabilityCategory::text_and_writing,
        "Find likely secrets and personal identifiers in UTF-8 text and produce a redacted preview.",
        "text document redact credentials API keys tokens passwords email telephone custom identifiers",
        "FULL_PLAN.md §40", ImplementationState::in_progress, kSecretScrubberInputs, kSecretScrubberOutputs,
        kWindowsPlatform, kReadLocalFiles, {}, false, true, true, Reversibility::read_only, true),

    make_capability(
        "nudglet.capability.041", "Structured Data Workbench", CapabilityCategory::structured_data,
        "Inspect, format, validate, and semantically compare JSON, YAML, TOML, XML, and INI documents.",
        "JSON YAML TOML XML INI format validate compare", "FULL_PLAN.md §41",
        ImplementationState::in_progress, kStructuredDataInputs, kStructuredDataOutputs, kWindowsPlatform,
        kReadLocalFiles, {}, false, true, true, Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.042", "CSV Repair", CapabilityCategory::structured_data,
        "Diagnose CSV quoting, delimiters, field counts, headers, BOMs, encoding, and embedded newlines.",
        "CSV delimiter rows quoting fields header BOM encoding embedded newlines repair", "FULL_PLAN.md §42",
        ImplementationState::in_progress, kCsvRepairInputs, kCsvRepairOutputs, kWindowsPlatform,
        kReadLocalFiles, {}, false, true, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.043", "CSV Locale & Type Normalizer",
                    CapabilityCategory::structured_data,
                    "Normalize explicitly selected CSV column types and locale conventions without silently "
                    "converting identifiers.",
                    "CSV locale decimal grouping separators dates booleans identifiers", "FULL_PLAN.md §43",
                    ImplementationState::in_progress, kCsvLocaleInputs, kCsvLocaleOutputs, kWindowsPlatform,
                    kReadLocalFiles, {}, false, true, true, Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.044", "JSONL / NDJSON Repair", CapabilityCategory::structured_data,
        "Inspect newline-delimited JSON and recover valid records independently of malformed lines.",
        "JSONL NDJSON line repair recover schema truncated", "FULL_PLAN.md §44",
        ImplementationState::in_progress, kJsonlInputs, kJsonlOutputs, kWindowsPlatform, kReadLocalFiles, {},
        false, true, true, Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.045", "JSON Schema Inference & Validator", CapabilityCategory::structured_data,
        "Infer candidate JSON schemas and validate data against the supported JSON Schema Draft 2020-12 "
        "subset.",
        "JSON schema validate required types nested enumerations numeric bounds string patterns",
        "FULL_PLAN.md §45", ImplementationState::in_progress, kJsonSchemaInputs, kJsonSchemaOutputs,
        kWindowsPlatform, kReadLocalFiles, {}, false, true, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.046", "Regex Workbench", CapabilityCategory::structured_data,
                    "Test RE2-compatible expressions with captures, match ranges, escaping, and bounded "
                    "replacement previews.",
                    "regex regular expression captures replacement escape safe matching", "FULL_PLAN.md §46",
                    ImplementationState::in_progress, kRegexInputs, kRegexOutputs, kWindowsPlatform, {}, {},
                    false, true, true, Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.047", "Encoding & Line Ending Doctor", CapabilityCategory::structured_data,
        "Diagnose supported text encodings, mojibake, mixed newlines, and review-only conversions.",
        "encoding UTF-8 UTF-16 legacy mojibake newline CRLF", "FULL_PLAN.md §47",
        ImplementationState::in_progress, kEncodingDoctorInputs, kEncodingDoctorOutputs, kWindowsPlatform,
        kReadLocalFiles, {}, false, true, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.048", "JWT / JWS Inspector", CapabilityCategory::structured_data,
                    "Inspect compact JWT and JWS structure, claims, and signature metadata without claiming "
                    "verification.",
                    "JWT JWS token header payload issuer audience expiration algorithm signature",
                    "FULL_PLAN.md §48", ImplementationState::in_progress, kJwtInputs, kJwtOutputs,
                    kWindowsPlatform, {}, {}, false, true, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.049", "PEM & Certificate Bundle Inspector",
                    CapabilityCategory::structured_data,
                    "Inspect PEM blocks and bounded certificate metadata without verifying trust.",
                    "PEM X.509 TLS certificate public key private key bundle", "FULL_PLAN.md §49",
                    ImplementationState::in_progress, kPemInputs, kPemOutputs, kWindowsPlatform,
                    kReadLocalFiles, {}, false, false, false, Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.050", "OpenAPI Contract Diff", CapabilityCategory::structured_data,
        "Compare OpenAPI 3.x documents for endpoint, parameter, authentication, and schema changes.",
        "OpenAPI 3 API contract endpoint response request schema security diff", "FULL_PLAN.md §50",
        ImplementationState::in_progress, kOpenApiInputs, kOpenApiOutputs, kWindowsPlatform, kReadLocalFiles,
        {}, false, false, false, Reversibility::read_only, true),

    make_capability("nudglet.capability.051", "Secret Scanner", CapabilityCategory::project_diagnostics,
                    "Scan selected project files for likely credentials and secrets with redacted output.",
                    "secret API key credential token private key scan", "FULL_PLAN.md §51",
                    ImplementationState::in_progress, kDirectoryInputs, kSecretScannerOutputs,
                    kWindowsPlatform, kReadLocalFiles, {}, true, false, false, Reversibility::read_only,
                    true),
    make_capability(
        "nudglet.capability.052", "Log Timeline Correlator", CapabilityCategory::project_diagnostics,
        "Align bounded logs into a normalized timeline with source-visible clock corrections.",
        "logs timeline correlate timestamp timezone clock offset duplicate events", "FULL_PLAN.md §52",
        ImplementationState::in_progress, kLogTimelineInputs, kLogTimelineOutputs, kWindowsPlatform,
        kReadLocalFiles, {}, true, false, true, Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.053", "Stack Trace Organizer", CapabilityCategory::project_diagnostics,
        "Group duplicate and similar stack traces and find repeated source locations.",
        "stack trace crash exception group duplicate similarity source location", "FULL_PLAN.md §53",
        ImplementationState::in_progress, kStackTraceInputs, kStackTraceOutputs, kWindowsPlatform,
        kReadLocalFiles, {}, true, true, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.054", "Git Patch & Conflict Inspector",
                    CapabilityCategory::project_diagnostics,
                    "Inspect Git patches and detect conflict markers without writing files.",
                    "Git diff patch merge conflict hunk context whitespace binary dry-run",
                    "FULL_PLAN.md §54", ImplementationState::in_progress, kGitPatchInputs, kGitPatchOutputs,
                    kWindowsPlatform, kReadLocalFiles, {}, true, true, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.055", "Configuration File Doctor",
                    CapabilityCategory::project_diagnostics,
                    "Validate configuration files and identify common mistakes.", "config TOML YAML JSON",
                    "FULL_PLAN.md §55", ImplementationState::in_progress, kConfigurationDoctorInputs,
                    kConfigurationDoctorOutputs, kWindowsPlatform, kReadLocalFiles, {}, true, false, true,
                    Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.056", "Dependency License & SBOM Auditor",
        CapabilityCategory::project_diagnostics,
        "Audit explicit npm, Cargo, and vcpkg dependency documents and generate deterministic SBOMs.",
        "license SBOM dependencies SPDX CycloneDX npm Cargo vcpkg", "FULL_PLAN.md §56",
        ImplementationState::in_progress, kDependencySbomInputs, kDependencySbomOutputs, kWindowsPlatform,
        kReadLocalFiles, {}, true, true, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.057", "SQL Schema & Migration Diff",
                    CapabilityCategory::project_diagnostics,
                    "Compare conservative SQLite and PostgreSQL schema snapshots and inspect migrations "
                    "without execution.",
                    "SQL database schema migration SQLite PostgreSQL DDL", "FULL_PLAN.md §57",
                    ImplementationState::in_progress, kSqlSchemaInputs, kSqlSchemaOutputs, kWindowsPlatform,
                    kReadLocalFiles, {}, true, false, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.058", "Build Log Root-Cause Extractor",
                    CapabilityCategory::project_diagnostics,
                    "Parse bounded compiler and build logs into source-located diagnostics, likely root "
                    "causes, and possible cascades.",
                    "build compiler error log missing dependency linker configuration cascade",
                    "FULL_PLAN.md §58", ImplementationState::in_progress, kBuildLogInputs, kBuildLogOutputs,
                    kAllPlatforms, kReadLocalFiles, {}, true, false, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.059", "Binary & Hex Inspector",
                    CapabilityCategory::project_diagnostics,
                    "Inspect binary files with bounded hexadecimal and ASCII views, signatures, header fields, "
                    "byte comparisons, and explicit region extraction.",
                    "binary hex bytes file signature compare extract", "FULL_PLAN.md §59",
                    ImplementationState::in_progress, kDirectoryInputs, kDiagnosticOutputs,
                    kAllPlatforms, kReadLocalFiles, {}, true, true, true, Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.060", "Release Artifact Preflight", CapabilityCategory::project_diagnostics,
        "Check selected release packages for runtime libraries, resources, architecture, debug artifacts, "
        "licenses, version metadata, duplicate files, size, and target-platform naming issues.",
        "release artifact package runtime library resource architecture debug license version duplicate size name",
        "FULL_PLAN.md §60", ImplementationState::in_progress, kReleaseArtifactInputs,
        kReleaseArtifactOutputs, kAllPlatforms, kReadLocalFiles, {}, true, false, true,
        Reversibility::read_only, true),

    make_capability(
        "nudglet.capability.061", "Link Rescue", CapabilityCategory::links_and_network,
        "Normalize and clean URLs, report duplicate query parameters, extract canonical URLs, and optionally "
        "resolve short links after explicit network consent.",
        "URL normalize tracking parameters percent decode canonical short link duplicate query", "FULL_PLAN.md §61",
        ImplementationState::in_progress, kLinkRescueInputs, kLinkRescueOutputs, kAllPlatforms,
        kLinkRescuePermissions, {}, true, true, true, Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.062", "Redirect Chain Auditor", CapabilityCategory::links_and_network,
        "Inspect explicit redirect chains and report hop statuses, destination changes, downgrade risks, loops, "
        "and final URLs while blocking nonpublic destinations.",
        "URL HTTP redirect chain status domain HTTPS downgrade loop SSRF", "FULL_PLAN.md §62",
        ImplementationState::in_progress, kRedirectAuditInputs, kRedirectAuditOutputs, kAllPlatforms,
        kNetworkAccess, {}, true, false, true, Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.063", "Domain Homograph Inspector", CapabilityCategory::links_and_network,
        "Analyze validated Unicode domains, Punycode, confusable characters, script mixing, and visual "
        "similarities without making maliciousness claims.",
        "IDN punycode homograph Unicode confusable scripts UTS 39 visual similarity", "FULL_PLAN.md §63",
        ImplementationState::in_progress, kDomainHomographInputs, kDomainHomographOutputs, kAllPlatforms,
        {}, {}, false, false, false, Reversibility::read_only, true),
    make_capability("nudglet.capability.064", "Batch Link Extractor & Deduplicator",
                    CapabilityCategory::links_and_network,
                    "Extract, normalize, and deduplicate HTTP(S) links from explicitly selected text sources.",
                    "URL extract deduplicate batch text markdown HTML source location export",
                    "FULL_PLAN.md §64", ImplementationState::in_progress, kBatchLinkInputs, kBatchLinkOutputs,
                    kAllPlatforms, kReadLocalFiles, {}, true, false, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.065", "Broken Link Checker", CapabilityCategory::links_and_network,
                    "Check local and public links while distinguishing network failures and requiring consent for requests.",
                    "URL HTTP status validation markdown HTML redirect timeout authentication DNS",
                    "FULL_PLAN.md §65", ImplementationState::in_progress, kBrokenLinkInputs,
                    kBrokenLinkOutputs, kAllPlatforms, kLinkRescuePermissions, {}, true, false, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.066", "HAR Privacy Sanitizer", CapabilityCategory::links_and_network,
                    "Redact sensitive request and response values from HAR files while retaining diagnostic structure.",
                    "HAR sanitize privacy headers cookies authorization token query email phone request body",
                    "FULL_PLAN.md §66", ImplementationState::in_progress, kHarSanitizerInputs,
                    kHarSanitizerOutputs, kAllPlatforms, kHarSanitizerPermissions, {}, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.067", "HAR Timeline Explorer", CapabilityCategory::links_and_network,
                    "Analyze request order, durations, statuses, redirects, resource types, transfer sizes, and timing bottlenecks.",
                    "HAR network waterfall timeline duration timing performance redirect resource status transfer repeated request",
                    "FULL_PLAN.md §67", ImplementationState::in_progress, kHarTimelineInputs,
                    kHarTimelineOutputs, kAllPlatforms, kReadLocalFiles, {}, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.068", "HTTP Response Diagnoser",
                    CapabilityCategory::links_and_network,
                    "Diagnose supplied HTTP messages for status, header, content, redirect, CORS, and payload issues.",
                    "HTTP status headers content type compression redirect CORS truncation TLS transport", "FULL_PLAN.md §68",
                    ImplementationState::in_progress, kHttpResponseInputs, kHttpResponseOutputs, kAllPlatforms,
                    kReadWriteLocalFiles, {}, false, true, true, Reversibility::reversible, true),
    make_capability("nudglet.capability.069", "DNS & TLS Diagnoser", CapabilityCategory::links_and_network,
                    "Query common DNS records and inspect TLS certificates only after explicit network consent.",
                    "DNS TLS SSL certificate network A AAAA CNAME MX TXT", "FULL_PLAN.md §69",
                    ImplementationState::in_progress, kDnsTlsInputs, kDnsTlsOutputs, kAllPlatforms,
                    kNetworkAccess, kDnsTlsDependencies, false, false, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.070", "URL Query Inspector & Diff",
                    CapabilityCategory::links_and_network,
                    "Decode, edit, and compare URL query parameters with sensitive values redacted by default.",
                    "URL query parameters compare decode duplicate missing value edit encode privacy redaction",
                    "FULL_PLAN.md §70", ImplementationState::in_progress, kUrlQueryInputs, kUrlQueryOutputs,
                    kAllPlatforms, {}, {}, false, true, false, Reversibility::read_only, true),

    make_capability("nudglet.capability.071", "File Identity & Signature Doctor",
                    CapabilityCategory::files_and_archives,
                    "Identify file formats from signatures and report extension mismatches.",
                    "file magic signature extension", "FULL_PLAN.md §71", ImplementationState::in_progress,
                    kFileInputs, kDiagnosticOutputs, kAllPlatforms, kReadLocalFiles, {}, false, false,
                    false, Reversibility::read_only, true),
    make_capability("nudglet.capability.072", "File & Folder Content Diff",
                    CapabilityCategory::files_and_archives,
                    "Compare local directory trees and report added, removed, changed, renamed, and metadata-different entries.",
                    "directory compare diff rename exact content metadata symlink safe",
                    "FULL_PLAN.md §72", ImplementationState::in_progress, kDirectoryInputs,
                    kDiagnosticOutputs, kAllPlatforms, kReadLocalFiles, {}, true, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.073", "Archive Inspector", CapabilityCategory::files_and_archives,
                    "Inspect supported archive entries and integrity, and selectively extract safe files.",
                    "ZIP TAR gzip XZ archive inspect list integrity selective extract", "FULL_PLAN.md §73",
                    ImplementationState::in_progress, kArchiveInspectorInputs, kArchiveInspectorOutputs,
                    kAllPlatforms, kArchiveInspectorPermissions, kArchiveInspectorDependencies, false, true, true,
                    Reversibility::reversible, true),
    make_capability("nudglet.capability.074", "Archive Safety Preflight",
                    CapabilityCategory::files_and_archives,
                    "Check archives for unsafe paths, links, collisions, expansion risks, and nested content before extraction.",
                    "ZIP archive bomb zip-slip traversal symlink case Unicode collision nested archive", "FULL_PLAN.md §74",
                    ImplementationState::in_progress, kArchiveSafetyInputs, kArchiveSafetyOutputs, kAllPlatforms,
                    kReadLocalFiles, kArchiveSafetyDependencies, false, true, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.075", "Cross-Platform Drive Preflight",
                    CapabilityCategory::files_and_archives,
                    "Check directory names and files against destination filesystem rules, including Unicode collisions.",
                    "filesystem portability FAT32 Windows macOS Unicode NFC case-fold", "FULL_PLAN.md §75",
                    ImplementationState::in_progress, kDirectoryInputs, kDiagnosticOutputs, kAllPlatforms,
                    kReadLocalFiles, kFilenamePortabilityDependencies, false, false, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.076", "Filename Portability & Collision Resolver",
                    CapabilityCategory::files_and_archives,
                    "Find incompatible filenames and preview normalized, collision-free replacements.",
                    "filename portability rename collision Unicode NFC case-fold reserved name extension",
                    "FULL_PLAN.md §76", ImplementationState::in_progress, kDirectoryInputs,
                    kFilenamePortabilityOutputs, kAllPlatforms, kReadLocalFiles,
                    kFilenamePortabilityDependencies, true, true, true, Reversibility::read_only, true),
    make_capability(
        "nudglet.capability.077", "Exact Duplicate Finder", CapabilityCategory::files_and_archives,
        "Find byte-identical files using streaming SHA-256 and exact-content confirmation; never delete files.",
        "duplicate files hash checksum SHA-256 streaming review", "FULL_PLAN.md §77",
        ImplementationState::in_progress, kDirectoryInputs, kExactDuplicateOutputs, kAllPlatforms,
        kReadLocalFiles, kExactDuplicateDependencies, true, true, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.078", "Near-Duplicate Document Finder",
                    CapabilityCategory::files_and_archives,
                    "Find substantially similar local documents despite formatting and export differences.",
                    "near duplicate similar document fingerprint MinHash OCR text extraction DOCX ODT PDF",
                    "FULL_PLAN.md §78", ImplementationState::in_progress, kNearDuplicateInputs,
                    kNearDuplicateOutputs, kAllPlatforms, kReadLocalFiles, kNearDuplicateDependencies, true, true,
                    true, Reversibility::read_only, true),
    make_capability("nudglet.capability.079", "Verified File Splitter & Joiner",
                    CapabilityCategory::files_and_archives,
                    "Split files into bounded checksummed chunks and reconstruct them only after full integrity verification.",
                    "split join checksum parts SHA-256 manifest transfer", "FULL_PLAN.md §79",
                    ImplementationState::in_progress, kVerifiedSplitterInputs, kVerifiedSplitterOutputs, kAllPlatforms,
                    kReadWriteLocalFiles, kVerifiedSplitterDependencies, false, true, true,
                    Reversibility::reversible, true),
    make_capability("nudglet.capability.080", "Folder Snapshot & Manifest",
                    CapabilityCategory::files_and_archives,
                    "Create bounded folder inventories, write explicit new manifests, and compare live or saved snapshots.",
                    "folder snapshot manifest inventory checksum SHA-256 change comparison", "FULL_PLAN.md §80",
                    ImplementationState::in_progress, kFolderSnapshotInputs, kFolderSnapshotOutputs, kAllPlatforms,
                    kReadWriteLocalFiles, kFolderSnapshotDependencies, false, true, true,
                    Reversibility::reversible, true),

    make_capability("nudglet.capability.081", "Audio Transcriber", CapabilityCategory::media,
                    "Transcribe speech locally with a caller-selected provider and disclose coverage.",
                    "audio speech to text transcription Whisper local offline subtitles SRT WebVTT",
                    "FULL_PLAN.md §81", ImplementationState::in_progress, kAudioTranscriberInputs,
                    kAudioTranscriberOutputs, kAllPlatforms, kReadWriteLocalFiles,
                    kAudioTranscriberDependencies, false, true, true, Reversibility::reversible, true),
    make_capability("nudglet.capability.082", "Subtitle Synchronizer", CapabilityCategory::media,
                    "Adjust subtitle timing to match audio and video.", "subtitle sync timing",
                    "FULL_PLAN.md §82", ImplementationState::in_progress, kSubtitleSyncInputs,
                    kSubtitleSyncOutputs, kAllPlatforms, kReadWriteLocalFiles, {}, false, true, true,
                    Reversibility::reversible, true),
    make_capability("nudglet.capability.083", "Subtitle Encoding & Format Repair", CapabilityCategory::media,
                    "Decode SRT, WebVTT, and ASS subtitles, normalize safe formatting issues, and report malformed cues.",
                    "subtitle SRT VTT WebVTT ASS UTF-8 UTF-16 Windows-1252 timestamps overlap encoding repair",
                    "FULL_PLAN.md §83", ImplementationState::in_progress, kSubtitleRepairInputs,
                    kSubtitleRepairOutputs, kAllPlatforms, kReadWriteLocalFiles,
                    kFilenamePortabilityDependencies, true, true, true, Reversibility::reversible, true),
    make_capability("nudglet.capability.084", "Audio Silence & Gap Inspector", CapabilityCategory::media,
                    "Inspect supported RIFF/WAVE audio for silence, gaps, low-volume regions, abrupt transitions, and repeated segments; optionally trim edge silence to a new file.",
                    "audio silence pause gap low-volume repeated samples RIFF WAVE trim",
                    "FULL_PLAN.md §84", ImplementationState::in_progress, kAudioGapInputs,
                    kAudioGapOutputs, kAllPlatforms, kReadWriteLocalFiles, {}, false, true, true,
                    Reversibility::reversible, true),
    make_capability("nudglet.capability.085", "Loudness & Clipping Auditor", CapabilityCategory::media,
                    "Measure decoded PCM loudness and peak/clipping indicators using BS.1770 and EBU Tech 3342 methods.",
                    "audio LUFS loudness true peak clipping sample peak channels LRA BS.1770 EBU 3342",
                    "FULL_PLAN.md §85", ImplementationState::in_progress, kLoudnessInputs,
                    kLoudnessOutputs, kAllPlatforms, kReadLocalFiles, {}, true, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.086", "Media Compatibility Doctor", CapabilityCategory::media,
                    "Inspect bounded media container and stream metadata and suggest least-destructive compatibility corrections.",
                    "audio video codec format profile level bit depth chroma frame rate sample rate audio layout subtitles MP4 WebM AVI WAVE",
                    "FULL_PLAN.md §86", ImplementationState::in_progress, kMediaCompatibilityInputs,
                    kMediaCompatibilityOutputs, kAllPlatforms, kReadLocalFiles, {}, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.087", "Video Frame Contact Sheet & Extractor",
                    CapabilityCategory::media, "Extract timestamp-selected video frames and produce a review contact sheet.",
                    "video frame timestamp interval scene change screenshot contact sheet PPM",
                    "FULL_PLAN.md §87", ImplementationState::in_progress, kVideoFrameInputs,
                    kVideoFrameOutputs, kAllPlatforms, kReadWriteLocalFiles, {}, false, true, true,
                    Reversibility::reversible, true),
    make_capability("nudglet.capability.088", "Media Metadata Privacy Cleaner", CapabilityCategory::media,
                    "Review and remove selected privacy-sensitive media metadata.",
                    "image JPEG PNG EXIF XMP IPTC location device software timestamps comments metadata privacy",
                    "FULL_PLAN.md §88", ImplementationState::in_progress, kMediaMetadataPrivacyInputs,
                    kMediaMetadataPrivacyOutputs, kAllPlatforms, kReadWriteLocalFiles, {}, false, true, true,
                    Reversibility::reversible, true),
    make_capability("nudglet.capability.089", "Corrupt Media Triage", CapabilityCategory::media,
                    "Inspect MP4 and QuickTime container indexes for structural damage without claiming content recovery.",
                    "corrupt video audio missing index damaged header truncation timestamp sample table MP4 QuickTime",
                    "FULL_PLAN.md §89", ImplementationState::in_progress, kCorruptMediaTriageInputs,
                    kCorruptMediaTriageOutputs, kAllPlatforms, kReadLocalFiles, {}, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.090", "Audio/Video Synchronization Diagnoser",
                    CapabilityCategory::media, "Measure audio/video offsets, drift, cadence irregularity, and timestamp discontinuities from supplied timeline evidence.",
                    "AV sync lip synchronization drift constant offset progressive drift variable frame rate VFR timestamps frame rate mismatch",
                    "FULL_PLAN.md §90", ImplementationState::in_progress, kAudioVideoSyncInputs,
                    kAudioVideoSyncOutputs, kAllPlatforms, {}, {}, false, true, true,
                    Reversibility::read_only, true),

    make_capability("nudglet.capability.091", "Local Network Drop",
                    CapabilityCategory::collaboration_and_workflows,
                    "Pair desktop devices locally and transfer files through an encrypted, integrity-verified session.",
                    "local network transfer LAN QR pairing encryption AES-GCM X25519 SHA-256 device confirmation",
                    "FULL_PLAN.md §91", ImplementationState::in_progress, kLocalNetworkDropInputs,
                    kLocalNetworkDropOutputs, kAllPlatforms, kLocalNetworkDropPermissions,
                    kLocalNetworkDropDependencies, false, true, true, Reversibility::reversible, true),
    make_capability("nudglet.capability.092", "Cross-Device Handoff",
                    CapabilityCategory::collaboration_and_workflows,
                    "Send explicitly selected desktop content through a paired local encrypted session after receiver consent.",
                    "device handoff transfer files text links images operation results consent encrypted",
                    "FULL_PLAN.md §92", ImplementationState::in_progress, kCrossDeviceHandoffInputs,
                    kCrossDeviceHandoffOutputs, kAllPlatforms, kLocalNetworkDropPermissions,
                    kLocalNetworkDropDependencies, true, true, true, Reversibility::reversible, true),
    make_capability("nudglet.capability.093", "VCF Contact Repair & Deduplicator",
                    CapabilityCategory::collaboration_and_workflows,
                    "Inspect, safely normalize, and find duplicate contacts in a bounded local vCard file.",
                    "VCF vCard contacts duplicate repair encoding folded lines UTF-8 UTF-16", "FULL_PLAN.md §93",
                    ImplementationState::in_progress, kVcfContactRepairInputs, kVcfContactRepairOutputs,
                    kAllPlatforms, kReadLocalFiles, kVcfContactRepairDependencies, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.094", "ICS Calendar Repair & Deduplicator",
                    CapabilityCategory::collaboration_and_workflows,
                    "Inspect bounded iCalendar events for duplicates, missing identifiers, invalid timestamps, "
                    "recurrence issues, and broken timezone references; preview only line-ending and folding "
                    "normalization without rewriting event semantics.",
                    "ICS iCalendar calendar event duplicate UID recurrence RRULE timezone TZID timestamp UTF-8 UTF-16",
                    "FULL_PLAN.md §94", ImplementationState::in_progress, kIcsCalendarInputs, kIcsCalendarOutputs,
                    kAllPlatforms, kReadLocalFiles, kIcsCalendarDependencies, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.095", "Email Archive Attachment Extractor",
                    CapabilityCategory::collaboration_and_workflows,
                    "Extract bounded EML and MBOX attachments using safe filenames, no-overwrite outputs, duplicate detection, and an integrity-checked source manifest.",
                    "email mailbox attachments MBOX EML MIME base64 quoted-printable duplicate SHA-256 manifest",
                    "FULL_PLAN.md §95", ImplementationState::in_progress, kEmailAttachmentInputs,
                    kEmailAttachmentOutputs, kAllPlatforms, kReadWriteLocalFiles, {}, true, false, true,
                    Reversibility::reversible, true),
    make_capability("nudglet.capability.096", "Email Authentication Header Analyzer",
                    CapabilityCategory::collaboration_and_workflows,
                    "Inspect supplied SPF, DKIM, DMARC, From, and Received headers without performing network verification.",
                    "email SPF DKIM DMARC authentication Received header alignment",
                    "FULL_PLAN.md §96", ImplementationState::in_progress, kEmailAuthenticationInputs,
                    kEmailAuthenticationOutputs, kAllPlatforms, kReadLocalFiles, {}, false, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.097", "Submission Package Validator",
                    CapabilityCategory::collaboration_and_workflows,
                    "Validate required submission files, names, formats, sizes, and available document facts.",
                    "submission package preflight requirements missing filenames signatures page sizes", "FULL_PLAN.md §97",
                    ImplementationState::in_progress, kSubmissionValidatorInputs, kSubmissionValidatorOutputs,
                    kAllPlatforms, kReadLocalFiles, kSubmissionValidatorDependencies, true, true, true,
                    Reversibility::read_only, true),
    make_capability("nudglet.capability.098", "Quick Capture Shelf",
                    CapabilityCategory::collaboration_and_workflows,
                    "Keep selected files, URLs, images, text, and operation results in a bounded temporary workspace.",
                    "clipboard capture shelf drag and drop temporary retention capture follow-up", "FULL_PLAN.md §98",
                    ImplementationState::in_progress, kQuickCaptureShelfInputs, kQuickCaptureShelfOutputs,
                    kAllPlatforms, kReadWriteLocalFiles, {}, false, true, false,
                    Reversibility::reversible, true),
    make_capability("nudglet.capability.099", "Workflow Composer",
                    CapabilityCategory::collaboration_and_workflows,
                    "Compose, preview, validate, and run reusable workflows from registered capabilities.",
                    "automation workflow compose pipeline typed inputs outputs conditions validation templates",
                    "FULL_PLAN.md §99", ImplementationState::in_progress, kWorkflowComposerInputs,
                    kWorkflowComposerOutputs, kAllPlatforms, kReadLocalFiles, {}, true, true, true,
                    Reversibility::unknown, true),
    make_capability("nudglet.capability.100", "Batch Action Queue",
                    CapabilityCategory::collaboration_and_workflows,
                    "Queue registered operations across selected files with bounded concurrency, progress, cancellation, retries, and failure isolation.",
                    "batch queue jobs progress retry cancel concurrency manifest", "FULL_PLAN.md §100",
                    ImplementationState::in_progress, kBatchActionInputs, kBatchActionOutputs,
                    kAllPlatforms, kReadWriteLocalFiles, {}, true, true, true,
                    Reversibility::reversible, true),
}};

[[nodiscard]] bool contains_case_insensitive(std::string_view text, std::string_view query) noexcept {
    if (query.empty()) {
        return true;
    }
    return std::search(text.begin(), text.end(), query.begin(), query.end(), [](char left, char right) {
               return std::tolower(static_cast<unsigned char>(left)) ==
                      std::tolower(static_cast<unsigned char>(right));
           }) != text.end();
}

} // namespace

std::span<const Capability> all_capabilities() noexcept { return kCapabilities; }

const Capability* find_capability(std::string_view identifier) noexcept {
    const auto found =
        std::find_if(kCapabilities.begin(), kCapabilities.end(), [identifier](const auto& capability) {
            return capability.descriptor.identifier == identifier;
        });
    return found == kCapabilities.end() ? nullptr : &*found;
}

std::vector<const Capability*> search_capabilities(std::string_view query) {
    std::vector<const Capability*> matches;
    if (query.empty()) {
        return matches;
    }
    for (const auto& capability : kCapabilities) {
        const auto& descriptor = capability.descriptor;
        if (contains_case_insensitive(descriptor.name, query) ||
            contains_case_insensitive(descriptor.description, query) ||
            contains_case_insensitive(descriptor.search_keywords, query) ||
            contains_case_insensitive(descriptor.identifier, query) ||
            contains_case_insensitive(to_string(descriptor.category), query)) {
            matches.push_back(&capability);
        }
    }
    return matches;
}

std::string_view to_string(CapabilityCategory category) noexcept {
    switch (category) {
    case CapabilityCategory::screen_and_visual:
        return "Screen, scanning, and visual extraction";
    case CapabilityCategory::pdf_and_documents:
        return "PDF and document diagnostics";
    case CapabilityCategory::image_integrity:
        return "Image integrity, metadata, and watermarks";
    case CapabilityCategory::text_and_writing:
        return "Text, writing, and document content";
    case CapabilityCategory::structured_data:
        return "Structured data and developer utilities";
    case CapabilityCategory::project_diagnostics:
        return "Project diagnostics and engineering workflows";
    case CapabilityCategory::links_and_network:
        return "Links, web diagnostics, and network content";
    case CapabilityCategory::files_and_archives:
        return "Files, archives, and cross-platform compatibility";
    case CapabilityCategory::media:
        return "Audio and video";
    case CapabilityCategory::collaboration_and_workflows:
        return "Collaboration and workflows";
    }
    return "Unknown category";
}

std::string_view to_string(ImplementationState state) noexcept {
    switch (state) {
    case ImplementationState::not_started:
        return "not_started";
    case ImplementationState::in_progress:
        return "in_progress";
    case ImplementationState::complete:
        return "complete";
    }
    return "unknown";
}

std::string_view to_string(PlatformSupport platform) noexcept {
    switch (platform) {
    case PlatformSupport::windows:
        return "windows";
    case PlatformSupport::macos:
        return "macos";
    case PlatformSupport::linux:
        return "linux";
    }
    return "unknown";
}

std::string_view to_string(PermissionRequirement permission) noexcept {
    switch (permission) {
    case PermissionRequirement::read_local_files:
        return "read_local_files";
    case PermissionRequirement::write_local_files:
        return "write_local_files";
    case PermissionRequirement::screen_capture:
        return "screen_capture";
    case PermissionRequirement::network_access:
        return "network_access";
    }
    return "unknown";
}

std::string_view to_string(Reversibility reversibility) noexcept {
    switch (reversibility) {
    case Reversibility::unknown:
        return "unknown";
    case Reversibility::read_only:
        return "read_only";
    case Reversibility::reversible:
        return "reversible";
    case Reversibility::irreversible:
        return "irreversible";
    }
    return "unknown";
}

} // namespace nudglet::capabilities
