# True PDF Redaction

`pdf redact` removes selected content from a new PDF and returns output only after independent parser, text, object-graph, and rendering checks succeed. The source file is read-only. The command writes the result with exclusive creation and verifies the exact output bytes. It never overwrites a selected input or an existing destination.

## Local worker and invocation

The command requires an explicit absolute path to the separately installed `nudglet-worker-pdf` executable. It never searches `PATH` or downloads a renderer. PDF analysis runs locally, and temporary PDF and render artifacts are created below Nudglet's private per-user cache directory.

```text
nudglet pdf redact --input /absolute/path/source.pdf --manifest /absolute/path/selections.json --output /absolute/path/redacted.pdf --pdfium-worker /absolute/path/nudglet-worker-pdf --json
```

`--password-file` optionally supplies a local PDF decryption password. The file is bounded to 4 KiB, is never printed, and has trailing line endings removed. A password is not accepted as a command-line argument. Signed documents require `--acknowledge-signature-invalidation`; this operation does not preserve or replace signatures.

## Desktop workflow

The **True PDF Redaction** workspace follows the same local qpdf/PDFium backend contract:

1. Select one source PDF, a reviewed selection manifest, and the separately installed `nudglet-worker-pdf` executable. A password file is optional.
2. Run **Preflight source & manifest**. The workspace reads the source and manifest within their fixed limits, performs qpdf source preflight, and pins those exact source bytes and selection values in memory for the next stage. Target matching occurs during the redaction operation, not during preflight.
3. Review the masked selection list and the source coverage report. Open and review the manifest and source document yourself: the workspace intentionally hides selector values, and `selector_evidence_id` is an audit label rather than proof that the target was visually selected. Confirm the selection scope before continuing.
4. Use **Visual page review** to enter a one-based page number or navigate with **Previous** and **Next**. Choosing a page-based manifest entry switches to its page automatically. An `image_region` entry is outlined on the rendered page for reference. The preview is rendered by the separately installed PDFium worker from the exact source bytes pinned during preflight, with temporary files in a private per-user workspace. The preview never edits the manifest or source PDF.
5. For a signed source, explicitly acknowledge signature invalidation. The operation does not re-sign.
6. Run **Redact & verify**. The workspace retains the output only after the backend's independent checks succeed. Review its source/output hashes, surface counts, and limitations.
7. Choose a new `.pdf` path and acknowledge the verification report. The workspace creates the output exclusively, never replaces an existing file, flushes it, and verifies the saved bytes by readback.

The desktop page has a page navigator and review-only PDF preview, but it does not provide a visual region drawing tool or manifest editor. Create and review the manifest separately, using the schema below and the example file. The selection list shows IDs, kinds, pages, and normalized regions while masking target values. Selecting a page-based manifest entry opens that page; an image-region entry gets a red outline on the preview, which is only a visual aid and does not prove that the target was selected correctly. Encrypted PDFs can still follow the manifest-based redaction path, but preview is unavailable because the existing isolated PDFium worker client does not accept a password. Changing the source, manifest, worker, or password file clears preflight facts, preview pixels, candidate bytes, and review acknowledgments. Cancel is available during preflight, page rendering, redaction/verification, and saving; the underlying qpdf and PDFium operations do not provide percentage progress.

The desktop workspace securely ensures a private per-user cache directory for temporary source, output, and render artifacts. It uses the separately installed PDFium worker selected by the user and does not search `PATH`, download a worker, or substitute a system temporary directory. The qpdf backend caps source input at 128 MiB, page count at 1,000, object count at 250,000, decoded streams at 512 MiB, selection count at 1,000, selector values at 4 KiB, and verified output at 256 MiB. The JSON manifest limit is 1 MiB and a password file is limited to 4 KiB.

## Selection manifest

The manifest is UTF-8 JSON, limited to 1 MiB and 1,000 selections. Each selection requires a unique short `id`, a unique `selector_evidence_id`, a `kind`, and a `selector_value`. Identifiers label reviewed selections; they do not stand in for automated source-selection evidence. Target values are used only locally and are omitted from reports and errors.

Supported `kind` values are `text`, `hidden_content`, `annotation`, `metadata_field`, `embedded_attachment`, and `image_region`.

- `text` and `hidden_content` match exact extracted text and may include a one-based `page_number`.
- `annotation` matches exact text in supported annotation objects and may include a one-based `page_number`.
- `metadata_field` matches exact text in supported document metadata.
- `embedded_attachment` matches exact text in supported attachment names or content.
- `image_region` requires a one-based `page_number` and normalized `region` with `x`, `y`, `width`, and `height` in the displayed page bounds. Its `selector_value` is a nonempty local label for that reviewed region.

See [the example selection manifest](../examples/true-pdf-redaction-selections.json). Unknown JSON properties, duplicate keys, malformed regions, unmatched selectors, and incomplete parser or verification coverage fail closed.

## Redaction and verification limits

This backend does not map selected text to glyph boxes. A matched text or hidden-text target causes the complete page to be raster-redacted. A selected annotation or a page containing annotations or form widgets also causes full-page raster redaction. Image-region selections black out the selected normalized rectangle and rasterize the page at 144 DPI. The source-page preview does not perform image OCR by default: text that exists only in scanned or raster image pixels must be found by the reviewer and described with a manually reviewed `image_region` manifest selection, unless the desktop workflow is explicitly configured with a local OCR worker, tessdata directory, and language IDs. In that case image-only pages are rendered at 200 DPI, OCR'd in the isolated Tesseract worker, and matched literals become merged normalized region selections with opaque IDs; recognized text is never reported. OCR is all-or-nothing across candidate pages and fails closed on partial, unavailable, or oversized evidence. Text on rasterized pages is no longer selectable and is not OCR'd back into a text layer.

The operation removes document metadata and embedded-file references and strips document actions, outlines, tagged structure, forms, and signatures from the output. It does not re-sign documents or preserve interactive content on rasterized pages; image-target OCR runs only when the desktop workflow is explicitly configured with a local OCR provider. A signed source requires explicit acknowledgment that its signatures will be invalidated. The verified report includes the source and output hashes, byte and page counts, selection count, and supported coverage limits; it never includes selected values.

The manifest is user-supplied selection input. `selector_evidence_id` is an audit label, not proof that a human visually selected the target. Review the source, selection scope, output PDF, and displayed limitations before sharing the result. Any unsupported selector or incomplete verification returns an error without publishing output bytes.
