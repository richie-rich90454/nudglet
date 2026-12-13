# Share Check

Share Check creates a local, reviewable list of potential disclosures before a document or image is shared. Findings identify a category, an opaque file/surface ID, an occurrence count, and an optional byte location. Matched text, OCR text, QR payloads, metadata values, filenames, and paths are omitted from findings and exported reports.

## Desktop workflow

Choose up to 64 local PDF or raster-image files and run analysis. The workspace stages each selected PDF once in a secured per-user cache, then supplies those same bounded bytes to the local qpdf structural reader and the sibling PDFium worker for page text and rendering. qpdf reads standard document-info values, decodes bounded values from supported PDF XMP metadata streams, scans annotation text, inventories file-attachment annotations, the embedded-file name tree, and catalog associated files, and scans supported embedded text, CSV, and TSV streams. XMP and attachment text is decoded only in local memory and is never included in findings or exported reports. Raster images are decoded locally. JPEG XMP extraction supports standard packets and bounded, reassembled extended packets; PNG extraction supports bounded compressed and uncompressed `iTXt`; WebP extraction supports `XMP ` chunks. The operation scans supported searchable text for common street addresses, email addresses, phone numbers, credentials, and API keys; checks supported JPEG, PNG, and WebP metadata for privacy categories; detects QR/barcode symbols without returning payloads; and can optionally run the installed local Tesseract worker with an explicitly selected local tessdata directory and language IDs.

Review findings and their source IDs, then set each disposition to needs review, approved for disclosure, exclude before sharing, or false positive. The report remains incomplete when an extraction surface or optional analysis could not be fully inspected. Export creates a new category-only JSON report and refuses to replace an existing file.

## CLI manifest workflow

The CLI core command accepts caller-extracted text, metadata, and parser-derived structural signals. It does not parse documents or images. Run:

```text
nudglet share check --manifest ./examples/share-check-manifest.json --json
```

Apply reviewed dispositions by repeating `--disposition FINDING_ID:DISPOSITION`, for example:

```text
nudglet share check --manifest ./examples/share-check-manifest.json --disposition 1:exclude_before_sharing --json
```

Manifest file and surface IDs must be opaque review tokens. The manifest itself is local input and may contain sensitive values; the command does not write or echo those values in its result.

## Bounds and coverage

Extraction accepts at most 64 files, 64 MiB per file, 256 pages per PDF, 1,024 aggregate PDF pages, 32 rendered/image surfaces, 32 million pixels per image, 128 MiB aggregate decoded raster data, 8 MiB of extracted text, and 16,384 findings. The worker and core enforce additional text, metadata, OCR-block, and image bounds. Cancellation stops pending work and private render artifacts are held in a secured per-user cache.

Optional face counting uses a separately installed local OpenCV worker and a cascade file selected by the user. It returns only counts and opaque source tokens; it does not return crops, face rectangles, or identity information. The worker is not installed by default, and missing workers, cascades, decode/render errors, skipped surfaces, per-surface count truncation, or operation limits keep face coverage incomplete. See the [face detection guide](SHARE_CHECK_FACE_DETECTION.md) for setup and limits.

PDF and raster XMP parsing is limited to 1 MiB per packet and rejects DTD/entity declarations; malformed, unsupported, or over-limit XMP keeps metadata coverage incomplete. Extended JPEG packets must reassemble completely, agree with any standard-packet GUID reference, and stay within the shared packet and chunk limits. Compressed PNG XMP `iTXt` packets must use the supported zlib method and inflate completely within the same packet limit. Embedded stream decoding is capped at 1 MiB per stream. Only UTF-8, BOM-marked UTF-16, or BOM-marked UTF-32 `text/plain`, `text/csv`, and `text/tab-separated-values` attachments are scanned. Unsupported attachment types, invalid text encodings, over-limit streams, and unreadable attachment trees keep structure coverage incomplete. Invisible, clipped, or occluded PDF text is not classified. OCR is optional and remains incomplete unless a local worker and selected language data are available and the operation completes. Raster image metadata inspection is limited to JPEG, PNG, and WebP; other supported raster formats are still decoded for QR analysis but have incomplete metadata coverage. A clean report with incomplete coverage is not evidence that the file contains no sensitive content.

The operation is read-only. It does not upload files, contact external services, or infer that unreported content is safe to share.
