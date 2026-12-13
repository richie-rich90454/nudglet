# Table Rescue raster adapter

`app/desktop/table_rescue_raster_adapter.h` exposes `adapt_table_rescue_raster`. It converts a decoded RGB24 `TableRescueSourceView` and a caller-selected crop into one `TableRescueCandidateEvidence` using the existing bounded `extract_screen_table` segmenter. The application must inject a `ScreenTableOcrCallback` backed by its configured local OCR implementation. Passing an empty callback intentionally leaves cells blank and editable; this adapter does not create or select an OCR engine.

```cpp
auto adapted = nudglet::desktop::adapt_table_rescue_raster(
    source_view, selected_crop, configured_local_ocr,
    maximum_candidates, maximum_total_cells, {}, cancellation);
if (const auto* error = std::get_if<nudglet::OperationError>(&adapted)) {
    // The adapter returns bounded, source-independent diagnostics.
    return *error;
}
auto result = std::get<nudglet::desktop::TableRescueRasterAdapterResult>(std::move(adapted));
auto candidates = std::move(result.candidates);
auto coverage_notes = std::move(result.coverage_notes);
```

Cell source bounds and row/column boundaries remain in full-image pixel coordinates, including the crop offset. The adapter marks boundary confidence as neutral `0.5` because the segmenter reports boundary positions and methods, not calibrated confidence. The OCR callback returns text only, so candidate and per-cell extraction confidence remain unknown. Coverage notes disclose segmentation method, OCR attempts/failures/output limits, findings counts, and those confidence limits without including source paths or OCR text. Possible merged cells remain review hints.

The adapter returns at most one candidate and checks the requested candidate and cell limits. The underlying segmenter applies its image, dimension, cell, text, finding, and OCR-output limits; cancellation is passed through segmentation and checked while evidence is mapped. Diagnostics contain fixed messages and do not echo callback errors, paths, pixels, or recognized words. This path performs local segmentation and injected OCR only; it does not decode images, capture screens, infer unseen tables, or verify the OCR result.

## Native desktop source workflow

The Table Rescue workspace has an explicit local file picker for one PDF or PNG, JPEG, BMP, TIFF, or WebP raster. It reads the selected file through a no-follow ordinary-file handle into a bounded in-memory snapshot and never writes to the source. PDF input is capped at 128 MiB. Raster input is capped at 64 MiB, 16 million decoded pixels, 16,384 pixels per dimension, and 64 MiB of decoded RGB output. Loading and extraction run off the UI thread and honor cancellation. A PDF is staged only in a private temporary workspace for the isolated PDFium worker; RAII cleanup removes that staged copy on success, failure, or cancellation. Windows remote and unclassified drives are rejected. POSIX systems do not provide a portable way for this workspace to distinguish all network mounts from local filesystems.

The desktop shell injects the PDF evidence provider through `TableRescueWorkspaceProviders::pdf_evidence`; the application entry point currently supplies `make_table_rescue_pdfium_provider()`, which uses the separately installed local `nudglet-worker-pdf`. The provider analyzes positioned PDF text only. It does not OCR scanned-only PDF pages, and its aligned text grouping is a review heuristic. Cell source bounds are disclosed in page points where the provider returns them; the workspace reports candidate coverage limits and does not claim that all tables on a page were found.

Raster inputs are decoded locally with FFmpeg and previewed in the workspace. Drag over the preview to select the extraction crop; the full-image dimensions and crop rectangle are shown in pixels, and returned cell bounds retain full-image coordinates. The built-in bounded segmentation adapter uses only the callback in `TableRescueWorkspaceProviders::raster_ocr` and processes the selected crop. A caller-supplied `raster_evidence` provider keeps its existing full-source callback contract, so it must declare whether it honors the selected crop in its coverage notes. The workspace can instead configure an explicitly selected local Tesseract data folder and installed language IDs. No language models are downloaded, and without configured OCR the cells remain editable with unknown extraction confidence. Provider geometry and coverage notes are shown with each candidate.

Corrections remain in the in-memory review model. CSV, TSV, and JSON exports are written to a newly created local path, never overwrite an existing file, and are checked by byte-for-byte readback. The `Clear source` control clears visible widget values, releases the selected source and report state, and zeroes the workspace-owned source, decoded-pixel, and report-string buffers before release. The raster preview, candidate geometry, and extraction report are evidence for manual review; they are not a guarantee of complete or accurate reconstruction.

## Direct CLI extraction

`nudglet table rescue --source ./report.pdf --format json` uses the isolated PDFium worker to extract positioned text and proposes table candidates from that evidence. It does not OCR scanned pages unless local Tesseract is explicitly configured. To enable scanned-PDF and raster OCR, supply `--tessdata ./tessdata --language eng`; each language ID must already be installed locally, and no language data is downloaded. PDF OCR can be bounded with `--ocr-dpi` (36–600, default 200) and `--ocr-max-pages` (1–1,000, default 100). OCR runs in the configured local worker. Direct image sources are decoded locally and analyzed as a whole image by default; use `--region X Y WIDTH HEIGHT` to select a crop in pixels.

Choose `--source-kind auto|pdf_document|scanned_document_raster|screenshot|image_report` to set source semantics. A PDF accepts `auto` or `pdf_document`; a raster accepts the three raster kinds or `auto`. Extraction reports provider coverage and limits. Review a zero-based ranked candidate with `--candidate INDEX`, apply edits with repeatable `--set-cell ROW,COLUMN=TEXT`, optionally choose a one-based `--header-row` and `--numeric-convention`, then write `--format csv|tsv|json --output NEW_FILE`. Existing output paths are never replaced. PDF input, page count, rendered pixels, OCR cells, image dimensions, and candidate size are bounded; page rendering and OCR may stop at those limits with a coverage note.
