# PDF Redaction Verifier

The verifier searches selected sensitive literals in PDF evidence while keeping matched values out of findings. Its status distinguishes a residual match, incomplete evidence, and no match within evidence explicitly declared complete. A no-match report never proves that the source PDF has been fully redacted.

## Local PDF backend

`verify_pdf_file_redaction_evidence` in `nudglet/diagnostics/pdf_redaction_pdf_backend.h` inspects a selected local PDF through the isolated PDFium worker and extracts bounded embedded text one page at a time. Each page result is cross-checked against the initial page count and input byte count. The backend also takes a bounded source snapshot for qpdf and compares the file bytes before and after PDFium extraction. A mismatch, worker failure, parser warning, or truncated page keeps the affected evidence incomplete. Evidence is retained only in the transient verifier input and is not copied into the returned report.

Rendered-page OCR is opt-in. Callers must supply an existing per-user private temporary root, a local tessdata directory, and exact installed Tesseract language IDs. The backend renders pages with PDFium, recognizes them in the isolated local OCR worker, and removes temporary render artifacts. An unavailable worker or language, partial OCR result, render failure, or artifact-cleanup failure remains inconclusive.

The read-only qpdf evidence path searches `/Info` strings, XMP metadata streams, annotation string values, and supported text attachments declared as UTF-8/UTF-16 text, JSON, or XML. It tokenizes page content and reachable form XObjects, and classifies text rendered with PDF text rendering modes 3 (invisible) and 7 (clipping only) separately from ordinary page text. qpdf evidence is bounded by the parser's input, object, decoded-stream, record, and byte limits. A source replacement detected between the pre/post snapshots, a qpdf warning, an unsupported string encoding, or a limit hit keeps affected coverage incomplete.

Coverage remains deliberately partial when relevant text surfaces are unsupported. The hidden-text classifier handles explicit rendering modes 3 and 7; it does not classify off-page, clipped by other operators, occluded, or optional-content-layer text. Custom-font character codes cannot always be mapped to Unicode from a content string. Page content and reachable XObjects are searched as parsed text. Other decodable streams are also scanned conservatively as possible content, but a match cannot be assigned to a rendered page and their presence keeps content and hidden-text coverage partial. Unsupported encodings and streams that exceed the configured bounds remain inconclusive. Annotation appearance streams and unsupported annotation values keep annotation coverage incomplete. Text attachments declared as UTF-8/UTF-16 text, JSON, or XML are searched; binary and non-text attachments are inventoried but not decoded, so attachment coverage remains incomplete when any such attachment is present. Without optional OCR, image-based sensitive text also remains unexamined.

These gaps prevent a complete-coverage no-match result for ordinary PDFs. A qpdf match is retained as a privacy-safe finding with its surface and page, while matched text is never included in the report. Encrypted PDFs without an explicitly accepted password remain inconclusive even if qpdf can parse their object graph.

The CLI `pdf verify-redactions --manifest FILE` accepts caller-supplied evidence and coverage. For local parsing, `pdf inspect-redactions --input FILE.pdf --manifest TARGETS.json --pdfium-worker PDFIUM_WORKER` uses the shared backend directly. The target manifest has this shape:

```json
{
  "targets": [
    {"id": "contact-address", "value": "person@example.invalid", "match_mode": "ascii_case_insensitive"}
  ]
}
```

The PDFium executable must be selected explicitly; it is never searched for or downloaded. The command uses qpdf for bounded metadata, annotation, supported textual-attachment, page-content, and explicit text-rendering-mode 3/7 evidence. Optional local rendered-page OCR requires all of `--ocr-worker`, `--tessdata`, and one or more exact `--ocr-language` IDs. OCR artifacts are created under Nudglet's private per-user cache directory. Reports omit target values and source paths. The manifest CLI does not infer complete coverage from a PDF path.

```text
nudglet pdf inspect-redactions --input ./submission.pdf --manifest ./redaction-targets.json --pdfium-worker /absolute/path/to/nudglet-worker-pdf
```

Embedded attachments are inventoried from `/Names /EmbeddedFiles` and file-attachment annotations: declared size, payload presence, bounded filter names, malformed or duplicate entries, and tree depth. Attachment names are compared against the caller's opaque targets, but only target IDs reach the report, and payload contents are never extracted or scanned. Any attachment therefore adds an explicit `attachment_payload_not_scanned` coverage gap; an incomplete inventory adds `attachment_inventory_incomplete`. A PDF with attachments is never reported as clean.

The backend is local-only. It does not upload source bytes or extracted text, and worker diagnostics are not forwarded into application logs. Report consumers should display the limitations together with the status and must not describe a scoped no-match as proof of successful redaction.
