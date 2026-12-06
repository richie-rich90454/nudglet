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
constexpr std::array<std::string_view, 2> kCsvRepairOutputs{
    "Row-level CSV diagnostics and source preview", "JSON report with review-only row candidates"};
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
constexpr std::array<PermissionRequirement, 1> kReadLocalFiles{PermissionRequirement::read_local_files};
constexpr std::array<PermissionRequirement, 2> kCitationPermissions{PermissionRequirement::read_local_files,
                                                                    PermissionRequirement::network_access};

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
                    "Decode QR codes and barcodes from supported image and document inputs.",
                    "qr barcode decode", "FULL_PLAN.md §1"),
    make_capability("nudglet.capability.002", "QR & Barcode Payload Builder",
                    CapabilityCategory::screen_and_visual,
                    "Generate QR codes and barcode payloads with printable and vector exports.",
                    "qr barcode generate", "FULL_PLAN.md §2"),
    make_capability("nudglet.capability.003", "Screen-to-Table Extractor",
                    CapabilityCategory::screen_and_visual,
                    "Turn a visible screen table into editable structured data.", "screen capture table ocr",
                    "FULL_PLAN.md §3"),
    make_capability("nudglet.capability.004", "Scrolling Capture Stitcher",
                    CapabilityCategory::screen_and_visual,
                    "Join overlapping scrolling captures into a continuous image or PDF.",
                    "scroll screenshot stitch", "FULL_PLAN.md §4"),
    make_capability("nudglet.capability.005", "Scan Batch Deskewer", CapabilityCategory::screen_and_visual,
                    "Rotate, deskew, and clean batches of scanned pages.", "scan rotate deskew",
                    "FULL_PLAN.md §5"),
    make_capability("nudglet.capability.006", "Document Photo Rectifier",
                    CapabilityCategory::screen_and_visual,
                    "Correct perspective, lighting, and orientation in document photographs.",
                    "document photo perspective", "FULL_PLAN.md §6"),
    make_capability("nudglet.capability.007", "Share Check", CapabilityCategory::screen_and_visual,
                    "Review documents and images for sensitive content before sharing.",
                    "privacy disclosure sensitive", "FULL_PLAN.md §7"),
    make_capability("nudglet.capability.008", "Redaction Verifier", CapabilityCategory::screen_and_visual,
                    "Verify that document redactions removed sensitive content.", "redaction verify PDF",
                    "FULL_PLAN.md §8"),
    make_capability("nudglet.capability.009", "Visual Difference & Alignment",
                    CapabilityCategory::screen_and_visual,
                    "Align two visual inputs and report their differences.", "image compare diff align",
                    "FULL_PLAN.md §9"),
    make_capability("nudglet.capability.010", "Visual Duplicate Clusterer",
                    CapabilityCategory::screen_and_visual,
                    "Group visually similar images into reviewable duplicate clusters.",
                    "image duplicate similarity", "FULL_PLAN.md §10"),

    make_capability("nudglet.capability.011", "Upload Doctor", CapabilityCategory::pdf_and_documents,
                    "Check documents and images for common upload and submission problems.",
                    "upload preflight document", "FULL_PLAN.md §11"),
    make_capability("nudglet.capability.012", "Keep This Page Sharp", CapabilityCategory::pdf_and_documents,
                    "Improve page sharpness for its intended display or print size.", "sharpen page image",
                    "FULL_PLAN.md §12"),
    make_capability("nudglet.capability.013", "Table Rescue", CapabilityCategory::pdf_and_documents,
                    "Extract tables from documents into editable structured formats.",
                    "extract table PDF spreadsheet", "FULL_PLAN.md §13"),
    make_capability("nudglet.capability.014", "PDF Structure Doctor", CapabilityCategory::pdf_and_documents,
                    "Inspect PDF structure and explain common integrity problems.",
                    "PDF inspect structure repair", "FULL_PLAN.md §14"),
    make_capability("nudglet.capability.015", "Searchable PDF Maker", CapabilityCategory::pdf_and_documents,
                    "Add a searchable text layer to scanned PDF pages.", "PDF OCR searchable",
                    "FULL_PLAN.md §15"),
    make_capability("nudglet.capability.016", "True PDF Redaction", CapabilityCategory::pdf_and_documents,
                    "Remove selected text and graphics from PDFs with verifiable redaction.",
                    "PDF secure redact", "FULL_PLAN.md §16"),
    make_capability("nudglet.capability.017", "PDF Geometry Normalizer",
                    CapabilityCategory::pdf_and_documents,
                    "Normalize PDF page sizes, rotations, boxes, and geometry.",
                    "PDF pagesize rotate geometry", "FULL_PLAN.md §17"),
    make_capability("nudglet.capability.018", "PDF Font & Glyph Auditor",
                    CapabilityCategory::pdf_and_documents,
                    "Audit PDF fonts, glyph coverage, and text rendering risks.", "PDF fonts glyph embed",
                    "FULL_PLAN.md §18"),
    make_capability("nudglet.capability.019", "PDF Form & Annotation Integrity Doctor",
                    CapabilityCategory::pdf_and_documents,
                    "Inspect PDF form fields and annotations for integrity problems.",
                    "PDF forms annotations", "FULL_PLAN.md §19"),
    make_capability("nudglet.capability.020", "PDF Submission Preflight",
                    CapabilityCategory::pdf_and_documents,
                    "Check a PDF package against submission requirements before delivery.",
                    "PDF submission validate", "FULL_PLAN.md §20"),

    make_capability("nudglet.capability.021", "Image Metadata & Privacy Auditor",
                    CapabilityCategory::image_integrity,
                    "Inspect image metadata and flag privacy-sensitive fields.",
                    "image EXIF metadata privacy", "FULL_PLAN.md §21"),
    make_capability("nudglet.capability.022", "Watermark Studio", CapabilityCategory::image_integrity,
                    "Add and manage visible watermarks on image and document outputs.", "image PDF watermark",
                    "FULL_PLAN.md §22"),
    make_capability("nudglet.capability.023", "Authorized Visible Watermark Cleanup",
                    CapabilityCategory::image_integrity,
                    "Clean up visible watermarks in content the user is authorized to edit.",
                    "watermark cleanup authorized", "FULL_PLAN.md §23"),
    make_capability("nudglet.capability.024", "AI Provenance Inspector", CapabilityCategory::image_integrity,
                    "Inspect available indicators of AI-generated image provenance.",
                    "AI image provenance metadata", "FULL_PLAN.md §24"),
    make_capability("nudglet.capability.025", "Image Color Profile Doctor",
                    CapabilityCategory::image_integrity,
                    "Inspect and correct image color profile compatibility.", "image ICC color profile",
                    "FULL_PLAN.md §25"),
    make_capability("nudglet.capability.026", "Alpha Edge & Halo Repair", CapabilityCategory::image_integrity,
                    "Repair fringe and halo artifacts around transparent image edges.",
                    "image alpha transparency halo", "FULL_PLAN.md §26"),
    make_capability("nudglet.capability.027", "Image Format Compatibility Doctor",
                    CapabilityCategory::image_integrity,
                    "Check image formats and encoding choices for destination compatibility.",
                    "image convert format compatibility", "FULL_PLAN.md §27"),
    make_capability("nudglet.capability.028", "Animated Image Integrity Doctor",
                    CapabilityCategory::image_integrity,
                    "Inspect animation frames, timing, and container integrity.", "GIF APNG animation frames",
                    "FULL_PLAN.md §28"),
    make_capability("nudglet.capability.029", "EXIF Timestamp & Timezone Corrector",
                    CapabilityCategory::image_integrity,
                    "Correct image capture timestamps and timezone metadata.",
                    "EXIF photo timestamp timezone", "FULL_PLAN.md §29"),
    make_capability("nudglet.capability.030", "Image Print-Size Preflight",
                    CapabilityCategory::image_integrity,
                    "Estimate image print dimensions and resolution suitability.",
                    "image DPI print resolution", "FULL_PLAN.md §30"),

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
        "Inspect, transform, and validate common structured data.", "JSON CSV YAML data", "FULL_PLAN.md §41"),
    make_capability("nudglet.capability.042", "CSV Repair", CapabilityCategory::structured_data,
                    "Diagnose CSV quoting, delimiters, field counts, headers, BOMs, encoding, and embedded newlines.",
                    "CSV delimiter rows quoting fields header BOM encoding embedded newlines repair",
                    "FULL_PLAN.md §42", ImplementationState::in_progress, kCsvRepairInputs, kCsvRepairOutputs,
                    kWindowsPlatform, kReadLocalFiles, {}, false, true, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.043", "CSV Locale & Type Normalizer",
                    CapabilityCategory::structured_data,
                    "Normalize CSV locale conventions and infer consistent data types.",
                    "CSV locale dates numbers", "FULL_PLAN.md §43"),
    make_capability("nudglet.capability.044", "JSONL / NDJSON Repair", CapabilityCategory::structured_data,
                    "Find and repair malformed newline-delimited JSON records.", "JSONL NDJSON line repair",
                    "FULL_PLAN.md §44"),
    make_capability(
        "nudglet.capability.045", "JSON Schema Inference & Validator", CapabilityCategory::structured_data,
        "Infer JSON schemas and validate data against a schema.", "JSON schema validate", "FULL_PLAN.md §45"),
    make_capability("nudglet.capability.046", "Regex Workbench", CapabilityCategory::structured_data,
                    "Build, inspect, and test regular expressions against sample text.",
                    "regex regular expression", "FULL_PLAN.md §46"),
    make_capability("nudglet.capability.047", "Encoding & Line Ending Doctor",
                    CapabilityCategory::structured_data,
                    "Detect text encodings and inspect or convert line endings.",
                    "encoding UTF-8 newline CRLF", "FULL_PLAN.md §47"),
    make_capability("nudglet.capability.048", "JWT / JWS Inspector", CapabilityCategory::structured_data,
                    "Inspect JSON web tokens and signatures without exposing secrets by default.",
                    "JWT JWS token", "FULL_PLAN.md §48"),
    make_capability("nudglet.capability.049", "PEM & Certificate Bundle Inspector",
                    CapabilityCategory::structured_data,
                    "Inspect PEM blocks and certificate bundle structure.", "PEM X.509 TLS certificate",
                    "FULL_PLAN.md §49"),
    make_capability("nudglet.capability.050", "OpenAPI Contract Diff", CapabilityCategory::structured_data,
                    "Compare OpenAPI specifications and summarize contract changes.",
                    "OpenAPI Swagger API diff", "FULL_PLAN.md §50"),

    make_capability("nudglet.capability.051", "Secret Scanner", CapabilityCategory::project_diagnostics,
                    "Scan selected project files for likely credentials and secrets.",
                    "secret API key credential scan", "FULL_PLAN.md §51"),
    make_capability("nudglet.capability.052", "Log Timeline Correlator",
                    CapabilityCategory::project_diagnostics,
                    "Align log events into a searchable cross-file timeline.", "logs timeline correlate",
                    "FULL_PLAN.md §52"),
    make_capability("nudglet.capability.053", "Stack Trace Organizer",
                    CapabilityCategory::project_diagnostics,
                    "Group and annotate stack traces from application logs.", "stack trace crash organize",
                    "FULL_PLAN.md §53"),
    make_capability("nudglet.capability.054", "Git Patch & Conflict Inspector",
                    CapabilityCategory::project_diagnostics,
                    "Inspect Git patches and explain merge-conflict regions.",
                    "Git diff patch merge conflict", "FULL_PLAN.md §54"),
    make_capability("nudglet.capability.055", "Configuration File Doctor",
                    CapabilityCategory::project_diagnostics,
                    "Validate configuration files and identify common mistakes.", "config TOML YAML JSON",
                    "FULL_PLAN.md §55"),
    make_capability("nudglet.capability.056", "Dependency License & SBOM Auditor",
                    CapabilityCategory::project_diagnostics,
                    "Review dependency licenses and software bill of materials data.",
                    "license SBOM dependencies", "FULL_PLAN.md §56"),
    make_capability("nudglet.capability.057", "SQL Schema & Migration Diff",
                    CapabilityCategory::project_diagnostics, "Compare SQL schemas and migration effects.",
                    "SQL database schema migration", "FULL_PLAN.md §57"),
    make_capability("nudglet.capability.058", "Build Log Root-Cause Extractor",
                    CapabilityCategory::project_diagnostics,
                    "Extract likely root causes from compiler and build logs.", "build compiler error log",
                    "FULL_PLAN.md §58"),
    make_capability("nudglet.capability.059", "Binary & Hex Inspector",
                    CapabilityCategory::project_diagnostics,
                    "Inspect binary files as structured bytes and hexadecimal data.", "binary hex bytes file",
                    "FULL_PLAN.md §59"),
    make_capability("nudglet.capability.060", "Release Artifact Preflight",
                    CapabilityCategory::project_diagnostics,
                    "Check release artifacts for completeness and packaging problems.",
                    "release build package validate", "FULL_PLAN.md §60"),

    make_capability("nudglet.capability.061", "Link Rescue", CapabilityCategory::links_and_network,
                    "Find likely working alternatives for broken or moved links.", "URL broken link repair",
                    "FULL_PLAN.md §61"),
    make_capability("nudglet.capability.062", "Redirect Chain Auditor", CapabilityCategory::links_and_network,
                    "Inspect redirects and report long or unsafe URL chains.", "URL HTTP redirect chain",
                    "FULL_PLAN.md §62"),
    make_capability("nudglet.capability.063", "Domain Homograph Inspector",
                    CapabilityCategory::links_and_network,
                    "Inspect domains for Unicode lookalikes and deceptive spellings.",
                    "IDN punycode homograph phishing", "FULL_PLAN.md §63"),
    make_capability("nudglet.capability.064", "Batch Link Extractor & Deduplicator",
                    CapabilityCategory::links_and_network,
                    "Extract URLs from selected inputs and remove duplicates.",
                    "URL extract deduplicate batch", "FULL_PLAN.md §64"),
    make_capability("nudglet.capability.065", "Broken Link Checker", CapabilityCategory::links_and_network,
                    "Check a collection of URLs and report broken destinations.",
                    "URL HTTP status validation", "FULL_PLAN.md §65"),
    make_capability("nudglet.capability.066", "HAR Privacy Sanitizer", CapabilityCategory::links_and_network,
                    "Remove selected sensitive values from HTTP archive files.",
                    "HAR sanitize privacy headers", "FULL_PLAN.md §66"),
    make_capability("nudglet.capability.067", "HAR Timeline Explorer", CapabilityCategory::links_and_network,
                    "Explore request timing and dependencies in HTTP archive files.",
                    "HAR network waterfall timeline", "FULL_PLAN.md §67"),
    make_capability("nudglet.capability.068", "HTTP Response Diagnoser",
                    CapabilityCategory::links_and_network,
                    "Explain HTTP response and header behavior for a destination.",
                    "HTTP status headers diagnose", "FULL_PLAN.md §68"),
    make_capability("nudglet.capability.069", "DNS & TLS Diagnoser", CapabilityCategory::links_and_network,
                    "Diagnose DNS resolution and TLS certificate problems.",
                    "DNS TLS SSL certificate network", "FULL_PLAN.md §69"),
    make_capability("nudglet.capability.070", "URL Query Inspector & Diff",
                    CapabilityCategory::links_and_network,
                    "Parse URL query parameters and compare their changes.", "URL query parameters compare",
                    "FULL_PLAN.md §70"),

    make_capability("nudglet.capability.071", "File Identity & Signature Doctor",
                    CapabilityCategory::files_and_archives,
                    "Identify file formats from signatures and report extension mismatches.",
                    "file magic signature extension", "FULL_PLAN.md §71", ImplementationState::in_progress,
                    kFileInputs, kDiagnosticOutputs, kWindowsPlatform, kReadLocalFiles, {}, false, false,
                    false, Reversibility::read_only, true),
    make_capability("nudglet.capability.072", "File & Folder Content Diff",
                    CapabilityCategory::files_and_archives,
                    "Compare file and folder contents and summarize differences.", "directory compare diff",
                    "FULL_PLAN.md §72"),
    make_capability("nudglet.capability.073", "Archive Inspector", CapabilityCategory::files_and_archives,
                    "Inspect archive contents, metadata, and directory structure.", "ZIP archive inspect",
                    "FULL_PLAN.md §73"),
    make_capability("nudglet.capability.074", "Archive Safety Preflight",
                    CapabilityCategory::files_and_archives,
                    "Check archives for unsafe paths, expansion risks, and malformed entries.",
                    "ZIP archive bomb safety", "FULL_PLAN.md §74"),
    make_capability("nudglet.capability.075", "Cross-Platform Drive Preflight",
                    CapabilityCategory::files_and_archives,
                    "Check directory names and files against destination filesystem rules.",
                    "filesystem portability FAT32 Windows", "FULL_PLAN.md §75",
                    ImplementationState::in_progress, kDirectoryInputs, kDiagnosticOutputs, kWindowsPlatform,
                    kReadLocalFiles, {}, false, false, true, Reversibility::read_only, true),
    make_capability("nudglet.capability.076", "Filename Portability & Collision Resolver",
                    CapabilityCategory::files_and_archives,
                    "Find incompatible filenames and propose safe collision-free replacements.",
                    "filename portability rename collision", "FULL_PLAN.md §76"),
    make_capability(
        "nudglet.capability.077", "Exact Duplicate Finder", CapabilityCategory::files_and_archives,
        "Find identical files by comparing their content.", "duplicate files hash", "FULL_PLAN.md §77"),
    make_capability("nudglet.capability.078", "Near-Duplicate Document Finder",
                    CapabilityCategory::files_and_archives,
                    "Find documents that are similar but not byte-for-byte identical.",
                    "similar duplicate documents", "FULL_PLAN.md §78"),
    make_capability("nudglet.capability.079", "Verified File Splitter & Joiner",
                    CapabilityCategory::files_and_archives,
                    "Split and rejoin files with integrity verification.", "split join checksum parts",
                    "FULL_PLAN.md §79"),
    make_capability("nudglet.capability.080", "Folder Snapshot & Manifest",
                    CapabilityCategory::files_and_archives,
                    "Create and compare manifests describing folder contents.",
                    "folder snapshot manifest inventory", "FULL_PLAN.md §80"),

    make_capability("nudglet.capability.081", "Audio Transcriber", CapabilityCategory::media,
                    "Transcribe speech from supported audio inputs.", "audio speech to text transcription",
                    "FULL_PLAN.md §81"),
    make_capability("nudglet.capability.082", "Subtitle Synchronizer", CapabilityCategory::media,
                    "Adjust subtitle timing to match audio and video.", "subtitle sync timing",
                    "FULL_PLAN.md §82"),
    make_capability("nudglet.capability.083", "Subtitle Encoding & Format Repair", CapabilityCategory::media,
                    "Repair subtitle encoding and format inconsistencies.", "subtitle SRT VTT encoding",
                    "FULL_PLAN.md §83"),
    make_capability("nudglet.capability.084", "Audio Silence & Gap Inspector", CapabilityCategory::media,
                    "Locate silence, gaps, and unexpected pauses in audio.", "audio silence pause gap",
                    "FULL_PLAN.md §84"),
    make_capability("nudglet.capability.085", "Loudness & Clipping Auditor", CapabilityCategory::media,
                    "Measure audio loudness and detect clipping risks.", "audio LUFS loudness clipping",
                    "FULL_PLAN.md §85"),
    make_capability("nudglet.capability.086", "Media Compatibility Doctor", CapabilityCategory::media,
                    "Check media containers and codecs for destination compatibility.",
                    "audio video codec format", "FULL_PLAN.md §86"),
    make_capability("nudglet.capability.087", "Video Frame Contact Sheet & Extractor",
                    CapabilityCategory::media, "Extract video frames and build a contact sheet for review.",
                    "video frame screenshot contact sheet", "FULL_PLAN.md §87"),
    make_capability("nudglet.capability.088", "Media Metadata Privacy Cleaner", CapabilityCategory::media,
                    "Review and remove selected privacy-sensitive media metadata.",
                    "video audio metadata privacy", "FULL_PLAN.md §88"),
    make_capability("nudglet.capability.089", "Corrupt Media Triage", CapabilityCategory::media,
                    "Inspect damaged media and identify recoverable portions.",
                    "corrupt video audio recovery", "FULL_PLAN.md §89"),
    make_capability("nudglet.capability.090", "Audio/Video Synchronization Diagnoser",
                    CapabilityCategory::media, "Diagnose timing offsets between audio and video streams.",
                    "AV sync lip synchronization drift", "FULL_PLAN.md §90"),

    make_capability("nudglet.capability.091", "Local Network Drop",
                    CapabilityCategory::collaboration_and_workflows,
                    "Transfer files between nearby devices on a local network.", "local network transfer LAN",
                    "FULL_PLAN.md §91"),
    make_capability("nudglet.capability.092", "Cross-Device Handoff",
                    CapabilityCategory::collaboration_and_workflows,
                    "Continue a selected task or artifact on another device.", "device handoff transfer",
                    "FULL_PLAN.md §92"),
    make_capability("nudglet.capability.093", "VCF Contact Repair & Deduplicator",
                    CapabilityCategory::collaboration_and_workflows,
                    "Repair contact-card records and find duplicate entries.", "VCF vCard contacts duplicate",
                    "FULL_PLAN.md §93"),
    make_capability("nudglet.capability.094", "ICS Calendar Repair & Deduplicator",
                    CapabilityCategory::collaboration_and_workflows,
                    "Repair calendar events and find duplicate entries.", "ICS iCalendar events duplicate",
                    "FULL_PLAN.md §94"),
    make_capability("nudglet.capability.095", "Email Archive Attachment Extractor",
                    CapabilityCategory::collaboration_and_workflows,
                    "Extract selected attachments from supported email archives.",
                    "email mailbox attachments MBOX", "FULL_PLAN.md §95"),
    make_capability("nudglet.capability.096", "Email Authentication Header Analyzer",
                    CapabilityCategory::collaboration_and_workflows,
                    "Inspect email authentication headers and summarize validation results.",
                    "email SPF DKIM DMARC", "FULL_PLAN.md §96"),
    make_capability("nudglet.capability.097", "Submission Package Validator",
                    CapabilityCategory::collaboration_and_workflows,
                    "Check a submission package against a declared checklist.",
                    "submission package preflight", "FULL_PLAN.md §97"),
    make_capability("nudglet.capability.098", "Quick Capture Shelf",
                    CapabilityCategory::collaboration_and_workflows,
                    "Keep recent captures and selected artifacts available for follow-up actions.",
                    "clipboard capture shelf", "FULL_PLAN.md §98"),
    make_capability("nudglet.capability.099", "Workflow Composer",
                    CapabilityCategory::collaboration_and_workflows,
                    "Compose reusable workflows from compatible capabilities.",
                    "automation workflow compose pipeline", "FULL_PLAN.md §99"),
    make_capability("nudglet.capability.100", "Batch Action Queue",
                    CapabilityCategory::collaboration_and_workflows,
                    "Queue and manage multiple operations with progress and cancellation.",
                    "batch queue jobs progress", "FULL_PLAN.md §100"),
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
