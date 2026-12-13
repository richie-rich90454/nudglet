# Keep This Page Sharp

Keep This Page Sharp has three workflows: inspect/compact a local PDF, recompress eligible image streams in a new PDF copy, and a separate measurement-based planner. Local PDF workflows read only the file you select; the planner uses the facts and image candidates you enter.

## Inspect and compact a local PDF

Choose **Local PDF**, select a regular local PDF, and choose **Inspect**. qpdf reports page count, media boxes, rotations, page/Form XObject image-resource relationships, image dimensions, encoded stream sizes, filters, and shared page use. The image list marks which images meet the initial JPEG eligibility checks. Inspection is read-only and makes no network calls.

Check any pages you want listed as protected, then choose **Save compact copy** and select a new destination. The writer asks qpdf to pack eligible non-stream PDF objects into object streams. It reopens the candidate before publication and requires warning-free parsing, unchanged page boxes and rotations, identical page-to-image resource coverage, and byte-for-byte equality of every reachable source stream. This includes image streams, page content, fonts, and profiles. The original source digest is checked again after saving. Publication uses a private sibling staging file and an atomic no-overwrite step. A copy is saved only when it is smaller than the source.

This compact-copy action is lossless PDF container compaction. Encoded image samples and all other reachable streams are reused exactly. It does not render pages, compare pixels, create previews, or meet a requested byte target. Protected-page checks explicitly compare geometry and image-resource coverage; the global stream check covers source streams across the document. Object numbering and dictionary packing can change.

## Optimize a local PDF to a maximum byte target

In **Local PDF**, enter **Maximum bytes**, **Maximum setting proxy**, and **Minimum pixels**. Check pages and images that must remain unchanged. To choose a supported candidate for one inspected image, select its row, choose a JPEG quality, and select **Apply to selected image**. The desktop selector offers 5-point values from 20 through 95; the CLI accepts any integer in that range. **Automatic target search** clears that explicit choice. Then choose **Optimize to target** and a new destination. The target is an upper bound: the output may be smaller. A new PDF is published only when a complete candidate measures at or below the target and passes independent qpdf reopen, page geometry, protected-content, noncandidate-stream, source-preservation, and exact output read-back checks. If the bounded search cannot meet the limit, no output is created and an existing destination is never replaced.

Only standalone, bounded 8-bit DeviceRGB JPEG (`/DCTDecode`) image streams without masks, custom decode arrays, or custom decode parameters are recompressed. Images on a protected page are automatically protected, including shared images referenced by any protected page. Explicitly protected image object IDs and images below the minimum-pixel threshold are also kept unchanged. Unsupported images remain unchanged. PDF page content, vectors, fonts, profiles, and other noncandidate streams must retain their original bytes. The PDF pages remain vector PDFs; whole-document rasterization is never used.

The normalized JPEG setting-loss proxy is `(integer FFmpeg qscale - 2) / 29`. The supported requested quality range is 20 through 95; those endpoints map to proxy values 1 and 0, with intermediate requests quantized to integer qscale. The desktop proxy ceiling defaults to 0.40; the CLI and API default to 0.50. This reports an encoder setting only. It is not a perceptual score, predicted visual difference, or image-acceptability guarantee. The maximum-proxy control filters generated candidates using this scale. The automatic search tries up to eight unique JPEG quality settings in descending order and writes complete PDF candidates within fixed decoded-pixel, candidate-byte, and candidate-write bounds. It is deterministic but greedy, not globally optimal. It may miss a feasible target. An explicit per-image setting is applied exactly or the operation fails; it is not replaced by another quality. Other eligible images remain under the automatic target search. A page-level preview is available in the desktop workspace after a verified output exists: select an affected page, choose the separately installed PDFium worker, and render the original and output at 96 DPI. The comparison shows both renders and reports mean absolute channel difference plus the percentage of pixels with a channel difference greater than 8/255. Preview is bounded to 4 megapixels and temporary artifacts are stored in a private cache workspace. Preview output is not an automated acceptability judgment.

### Command-line form

The CLI exposes the same bounded writer:

```text
nudglet pdf optimize-target-size --input <source.pdf> --output <new.pdf> --target-bytes <bytes> [options]
```

Required flags are `--input`, `--output`, and `--target-bytes`. The input must be a regular local PDF within the 128 MiB input cap. The output is a new path; existing files are never replaced. `--target-bytes` accepts 1 through 134,217,728 bytes. Optional flags are:

- `--protect-page <number>`: repeat for one-based pages that must remain unchanged.
- `--protect-image <object-id>`: repeat with exact qpdf image object IDs from inspection.
- `--minimum-image-pixels <count>`: 0 disables this threshold; maximum 64,000,000.
- `--maximum-quality-loss <value>`: 0 through 1; default 0.50. This is the normalized FFmpeg qscale setting proxy described above, not perceptual scoring.
- `--jpeg-quality-step <quality>`: repeat to provide a unique descending search sequence, from 95 through 20. At most eight values; default sequence is 90, 80, 70, 60, 50, 40.
- `--image-quality <object-id>=<quality>`: repeat to apply one exact JPEG quality to an image object ID from local inspection. Quality must be from 20 through 95 and must satisfy the configured setting-proxy ceiling. The selected image cannot also be protected or fall under another protection rule. Other eligible images remain automatic.
- `--maximum-decoded-pixels <count>`: aggregate decoded-pixel cap, default 64,000,000.
- `--maximum-candidate-bytes <bytes>`: aggregate temporary image-candidate cap, default 134,217,728.
- `--maximum-candidate-writes <count>`: complete PDF candidates to write, default 64; API maximum is 64.

The command emits JSON with source/output SHA-256 identities, the measured output byte count, target status, requested per-image quality selections, changed images, affected pages, and verification results when the operation returns a report. Changed-image records identify whether the quality was user-selected and include the qscale setting proxy. Exit code 0 means a published output met the target and every required check passed. Exit code 1 means the bounded search returned a target-miss report and no PDF was published. Input, option, unsupported-document, and verification errors use exit code 2; cancellation uses 130. The reported output byte count is measured by reading back the published file. A target miss may include the last candidate's measured size in `exact_output_pdf_bytes`, but `output_created` is false and that candidate was not saved.

The CLI does not render previews. The desktop preview requires the separately installed PDFium worker. Neither workflow uploads the PDF or changes the source.

The bounded reader accepts regular, non-symlink PDFs up to 128 MiB, with at most 512 pages, 250,000 PDF objects, and 8,192 image resources. Candidate output is bounded to 128 MiB; the compact-copy action additionally requires the output to be smaller than its source. Encrypted PDFs, qpdf parse warnings, digitally signed PDFs, pages with annotations, interactive forms, and unresolved page/Form image-resource relationships are outside the writer's preservation contract. qpdf parsing cannot be interrupted inside the library call; cancellation is checked around parse boundaries and during bounded file, resource, stream, and publication work. The inspector does not decode pixel values or assess visual quality.

## Plan a target size from measured facts

The separate planner estimates image recompression choices from page and image measurements that you enter. It does not use the local inspection results as planner inputs and does not produce image candidates. Its arbitrary, user-entered option IDs and byte/loss claims remain estimates: the local writer cannot apply those values because they do not contain verified encoded image bytes. To manually choose a real supported candidate for a local PDF, use the per-image JPEG quality control in **Local PDF**; the writer generates that candidate from the inspected image and verifies the exact resulting PDF before publication.

## Enter measured facts

Enter the source PDF byte count, maximum target bytes, and document-level shared fixed bytes. Add each page in order and enter its original page bytes, fixed non-image bytes, vector bytes, and font bytes. The fixed non-image amount must include the vector and font amounts. The planner checks that each page's fixed bytes plus image stream sizes equal its original page bytes, and that shared fixed bytes plus all page bytes equal the source size.

On **Image assets**, select a page, add each image resource as an asset, and enter its ID, original compressed bytes, and pixel count. Add measured changed-image candidates with an output byte count smaller than the original and a normalized quality-loss measurement from 0 to 1. Lower loss is preferred. The workspace adds an unchanged `source` option automatically. Candidate sizes and quality loss are supplied evidence; the workspace does not encode, render, or measure the candidates.

You can protect an entire page or a specific image. Protected content receives no recompression candidates and remains at its supplied original byte count in the plan. The **Minimum image pixels** setting also protects every asset below the entered pixel count. **Maximum image loss** omits candidate options whose supplied loss exceeds the ceiling. These are planning rules applied to the numbers you entered, not image-quality tests performed by the workspace.

Before planning, confirm that you independently measured all pages and images and accounted for shared or unsupported image data as fixed or protected content. These confirmations disclose the limits of the supplied coverage; they do not mean this workspace inspected the source document. If image resources are shared across pages or have unsupported filters, masks, or color spaces, do not enter them as independently mutable assets. The planner cannot model those resource relationships.

## Review the plan

Choose **Plan target size**. The **Page results** tab compares original and planned page byte estimates and reports protected pages and changed image counts. **Image decisions** lists the selected option ID, original and planned bytes, measured loss, and protection status for each supplied image. The summary includes the minimum estimated size, target feasibility, selected-image count, total quality cost, and any candidates removed by the loss ceiling.

The planner uses a deterministic greedy selection based on marginal measured quality cost per byte saved; it is bounded and is not globally optimal. A target is a maximum-size request, not an exact-size promise. If the minimum estimated size remains above the target, the plan reports the target as infeasible.

The **Plan review** tab remains an estimate only: its writer verification is **incomplete**, because manually entered options are measurements without candidate image bytes. Planning does not produce output or page previews. The planner's vector/font preservation flags describe its accounting model only. Use **Cancel** to stop planner or local-file work; canceled runs do not display partial plans.

## Bounds and unsupported coverage

- 512 pages, 2,048 image assets, and 4,096 candidate options maximum.
- 16 options per mutable image, including the automatic unchanged source option.
- Image pixel count is limited to 100 million per asset.
- Source and target byte counts are bounded by 1 TiB.
- Page, image, source, and candidate facts must reconcile exactly in the planner's accounting model.
- The local inspector parses actual page and image-resource relationships but does not decode image pixels, inspect visual appearance, or assess rendered quality.
- Recompression is limited to standalone 8-bit DeviceRGB JPEG streams that pass size and dictionary checks; runtime decode/encode failure leaves the image unchanged. Page placement DPI and perceptual image quality are not measured.
- The compact-copy workflow reuses every reachable stream byte and saves only when qpdf object packing makes the file smaller. The optimizer may return a verified output that is not smaller than the source if it still fits the requested maximum.
- Signed PDFs, encrypted PDFs, annotated pages, interactive forms, parse-warning documents, and unresolved resource graphs do not receive a rewritten PDF. No source file is modified or sent over a network.
