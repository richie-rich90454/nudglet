# PDF Geometry Normalizer

PDF Geometry Normalizer plans and applies page-box and content-transform changes without rasterizing the page. A plan can preserve each displayed page size, use a common canvas based on the largest displayed page, or fit pages to an explicit canvas. It includes output boxes, normalized rotation and UserUnit, a uniform scale, a PDF affine transform, and findings for mixed sizes, rotations, and origins.

## Bounded local qpdf backend

`nudglet/diagnostics/pdf_geometry_normalizer_qpdf_backend.h` provides the real-PDF integration:

- `inspect_pdf_geometry_pdf` parses exact local PDF bytes with qpdf; `inspect_pdf_geometry_file` reads a bounded regular local file without following a file symlink. Both resolve inherited MediaBox/CropBox values and PDF-defined default boxes, read rotation and UserUnit, and return the planner's document facts plus bounded structural evidence.
- `normalize_pdf_geometry_pdf` plans from those inspected facts, adds the plan's affine matrix as a PDF content stream, writes to a capped memory pipeline, reopens the exact bytes, checks every output page box, and compares the raw bytes of all original content/resource streams before returning the output.
- `normalize_pdf_geometry_file` reads a bounded local file, performs the same write and verification path, publishes to a new destination through a sibling staging file without replacing existing files, and compares the published file byte-for-byte with the verified writer output.

The parser accepts at most 128 MiB of source input, 250,000 qpdf objects, and 10,000 pages. Output is capped at 1 GiB. It does not decode or rasterize page content. Original non-structural streams are fingerprinted from their raw encoded bytes; normalization fails closed if qpdf changes any of them. The added matrix stream changes the page CTM, while the existing vector commands, inline image data, external image streams, fonts, and other resource streams remain byte-identical. qpdf structural object and cross-reference streams are excluded from that payload comparison because the writer may regenerate them.

The local writer currently rejects encrypted or signed PDFs, PDFs with annotations or interactive AcroForm fields, tagged PDFs, and documents with open actions, outlines, named destinations, page transitions, thumbnails, additional page actions, or article beads. These page-relative structures need coordinated updates to remain correctly positioned. It also rejects qpdf parser warnings and does not repair malformed input. A rewrite changes PDF bytes and may invalidate signatures, which is why signed input is not accepted. Reopening verifies the exact boxes and stream preservation; the backend does not render pages for a visual-difference check and does not claim complete ISO 32000 conformance.

The qpdf parser call itself is not interruptible. Cancellation is checked before and after parsing and between page, object, writing, and file-I/O checkpoints. Parser messages are not copied into user-facing errors.

## Facts manifest and local PDF workflows

The **Facts manifest** desktop tab and `geometry-plan` CLI command accept caller-supplied facts up to 16 MiB and 10,000 pages. They do not open a referenced PDF or inspect whether supplied box, rotation, digest, or UserUnit facts are correct. For this route, provide facts resolved by a trusted local PDF provider and resolve inherited boxes before planning:

```sh
nudglet pdf geometry-plan --manifest ./examples/pdf-geometry-facts.json
```

The **Local PDF** tab opens a selected regular local PDF up to 128 MiB, runs qpdf inspection, and displays page transforms, findings, and unsupported coverage before enabling **Save normalized copy…**. The save path uses the same matrix writer as the core backend, verifies every output page box and the unchanged raw content/resource streams after reopening, and publishes only to a new destination. `qpdf` parsing itself is not interruptible; cancellation is checked before and after parsing and at later checkpoints.

The CLI exposes the same local-file operation:

```sh
nudglet pdf geometry-normalize ./document.pdf --output ./document-normalized.pdf
nudglet pdf geometry-normalize ./document.pdf --output ./document-normalized.pdf \
  --canvas-policy explicit_canvas --canvas-width 612 --canvas-height 792
```

Supported canvas policies are `preserve_displayed_page_sizes`, `common_canvas_from_largest_page`, and `explicit_canvas`. The last requires both dimensions in points. `--origin-x` and `--origin-y` set the output origin; `--allow-upscaling` permits content enlargement. Success JSON includes page transforms, source and output digests, output size, and verification coverage. The output path must be absent and may not be the source path.

The provided [facts example](../examples/pdf-geometry-facts.json) covers two pages with different source rotations. Coordinates are PDF user-space values; output dimensions and origins are in points. Boxes are represented as `[left, bottom, right, top]`.

## Plan and preservation evidence

The manifest plan preview is not an output PDF. The planner sets `pdf_output_written` and `pdf_change_confirmed` to false. Its `vector_content_preserved_by_plan` and `embedded_image_samples_resampled_by_plan` fields describe the proposed matrix plan only. The qpdf backend writes a separate output and supplies output facts and stream-preservation evidence to the verifier; it does not change the planner's plan-only flags. Encryption, malformed-object repair, annotations, widgets, and tagged-content semantics are outside the supported qpdf write path.

The optional Writer evidence tab remains a separate caller-evidence review path. It accepts caller-supplied evidence and output page facts for the core verifier. The direct qpdf workflow above calls that verifier with facts and preservation evidence obtained from the exact reopened output. The caller-evidence tab itself still requires the user to supply all writer and reopen facts; it never upgrades those attestations into local inspection.

## Bounds and cancellation

Planning supports at most 10,000 pages and 2,000 findings. The caller-facts desktop input and evidence manifests are each limited to 16 MiB. The report panes display at most 500 per-page plans and 1 MiB each, with a message when display content is capped. Manifest reads are chunked and cancellable. JSON parsing is bounded but not interruptible mid-parse; the planner and verifier observe cancellation between pages, and canceled results are discarded. The local qpdf backend accepts up to 128 MiB of source input and caps output at 1 GiB; it saves only to a new absent destination. The desktop local-file workflow refuses network and unclassified Windows drives. POSIX cannot portably distinguish network mounts, so the backend only enforces regular non-symlink local-file properties there.

See the [workspace example](../examples/pdf-geometry-normalizer-workspace.md) for a review flow and the supplied-facts warning.
