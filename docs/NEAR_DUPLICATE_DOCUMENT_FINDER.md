# Near-Duplicate Document Finder

The finder compares local text extracted from explicitly selected documents. It applies Unicode NFKC normalization and case folding, forms word shingles up to width five, and estimates Jaccard similarity with 64-value MinHash fingerprints. Similarity is approximate and scores advance in increments of 1/64. Review the source documents before treating a match as meaningful.

Built-in extraction handles UTF-8 and BOM-marked UTF-16 text, XML/XHTML, DOCX main-body text, and ODT `content.xml`. PDF and image extraction use separately installed workers only after the user selects their paths and local language data. The finder never downloads workers or OCR models.

## PDF text and OCR

Select a local PDFium worker to extract embedded PDF text. If a local Tesseract worker, tessdata directory, and installed language IDs are also configured, PDFium inspects and extracts each PDF page in order. Pages with embedded non-whitespace text keep that evidence. Pages without searchable text are rendered at 144 DPI into a private temporary workspace and passed as bounded RGB24 pages to the isolated Tesseract worker. This supports scanned PDFs and mixed PDFs with both searchable and scanned pages. A page that contains some embedded text and a separate scanned image is treated as searchable and is not OCR'd.

For raster images, the finder decodes the selected bounded image in memory, stages its RGB24 pixels privately, and calls the isolated Tesseract worker. The report marks OCR use when at least one recognition result is accepted, including a successful no-text result; failed or incomplete recognition does not count as completed OCR coverage. It never includes extracted text.

The CLI accepts these explicit options on `files near-duplicates`:

- `--pdfium-worker PATH` enables embedded PDF text extraction.
- `--ocr-worker PATH --tessdata DIR --ocr-languages eng,chi_sim` enables local raster OCR. All three OCR options are required together.
- Scanned or mixed PDF OCR requires both the PDFium and OCR options. If PDFium is not selected, a PDF cannot be rendered for OCR and remains `engine_unavailable`.

The worker paths are started directly and are never searched through `PATH`. Tessdata is not modified. The selected language IDs are checked against the local worker's installed-language list before recognition. The native workspace provides file and folder pickers for both workers and tessdata; language IDs are entered explicitly.

PDF input size and page count follow the configured finder and PDFium worker limits. Each OCR page is limited to 16 megapixels, 16,384 pixels per dimension, and 48 MiB of RGB24 data; PDF pages are rendered at 144 DPI. Raster decoding, output text, batches, tokens, shingles, pair comparisons, and returned pairs also have hard limits. Temporary PDF and RGB24 artifacts are created privately and removed when processing ends, including failure paths.

Inputs remain unchanged and no network service is used. The report includes extraction status, method, and whether OCR contributed evidence, but never includes extracted document text.
