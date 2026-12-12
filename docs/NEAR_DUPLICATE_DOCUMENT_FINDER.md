# Near-Duplicate Document Finder

The finder compares local text extracted from explicitly selected documents. It applies Unicode NFKC normalization and case folding, forms word shingles up to width five, and estimates Jaccard similarity with 64-value MinHash fingerprints. Similarity is approximate and scores advance in increments of 1/64. Review the source documents before treating a match as meaningful.

Built-in extraction handles UTF-8 and BOM-marked UTF-16 text, XML/XHTML, DOCX main-body text, and ODT `content.xml`. The native workspace can also use a separately installed PDFium worker for bounded embedded-text extraction from PDF files. Select **Choose PDFium worker...** before scanning PDFs. The worker receives a private, temporary copy of each already bounded input, extracts pages in order, and the temporary workspace is removed after processing. PDFium extraction is not OCR: image-only pages produce no extractable text unless a separate local OCR provider is explicitly configured by the embedding application.

With no PDFium worker selected, PDFs are reported as `engine_unavailable`; no text is guessed from PDF bytes. A selected worker's page count, input byte count, page identity, truncation state, and aggregate output budget are checked before text enters fingerprinting. PDFium worker availability is optional and depends on installing the separately built worker executable.

The CLI accepts `--pdfium-worker PATH` on `files near-duplicates` to select an installed worker explicitly. The path is started directly and is never searched through `PATH`. The CLI bounds worker input and extracted text by the near-duplicate operation's per-file budgets and the PDFium protocol limits. Without the option, PDF inputs continue to report `engine_unavailable`.

File count, input and extracted-text bytes, embedded XML, tokens, shingles, pair comparisons, and returned pairs have configurable hard limits. The report includes extraction status and method, but never includes extracted document text. Inputs remain unchanged and no network service is used.
