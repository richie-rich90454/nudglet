# Searchable PDF Maker

Searchable PDF Maker creates a new PDF with an invisible OCR text layer over scanned pages. PDF rendering, OCR, and PDF writing run through separate local providers. The original file is not modified, and output is published only after independent verification.

## Desktop workflow

Open **Searchable PDF Maker**. Select the source PDF, a font, a local Tesseract `tessdata` folder, and a new output path. Load locally installed models, select the language model, assign its explicit BCP-47 tag, and add it to the job. Choose OCR resolution and minimum confidence, then select **Create and verify PDF**.

The workspace reports page coverage, searchable block counts, verification results, and provider limitations. It does not display OCR text in progress or coverage output. Cancel stops the active worker process when supported.

## Command line

```text
nudglet pdf make-searchable SOURCE.pdf --font FONT.ttf --tessdata TESSDATA_DIR \
  --language eng=en --output NEW.pdf --ocr-dpi 300 --minimum-confidence 0.50 --json
```

Repeat `--language MODEL_ID=BCP47_TAG` to use multiple installed models. OCR resolution is bounded from 36 to 600 DPI. Language data is selected locally and is never downloaded automatically.

Before publishing, the workflow reopens the candidate output with PDFium and checks PDF structure, OCR block coverage, page geometry, and rendered-page hashes. It then confirms the exact published bytes. Existing output files are not replaced. Reports contain bounded coverage and hash metadata, not OCR text.

## Provider and document limits

The PDFium worker, Tesseract worker, PoDoFo writer worker, source font, and selected local language data must be available. Unsupported encryption, signed documents, page geometry, text boxes, fonts, or other provider cases fail closed. The workflow does not claim OCR accuracy beyond the reported provider coverage and confidence information. Refer to the [example caller contract](../examples/searchable-pdf-maker.md) for the full input and limit details.
