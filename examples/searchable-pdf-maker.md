# Searchable PDF Maker

The command creates a new PDF with a local OCR text layer while retaining the source page visuals:

```powershell
nudglet pdf make-searchable `
  "C:\Documents\scan.pdf" `
  --font "C:\Fonts\NotoSans-Regular.ttf" `
  --tessdata "C:\OCR\tessdata" `
  --language eng=en `
  --output "C:\Documents\scan-searchable.pdf"
```

Use one `--language MODEL_ID=BCP47_TAG` option for each local model. Model IDs must match installed `*.traineddata` files in the selected tessdata directory; the tag is supplied explicitly and recorded in the output metadata. The command does not download or install language data. Local PDFium, Tesseract, and PoDoFo workers must be installed beside the application or selected with `--pdfium-worker`, `--ocr-worker`, and `--podofo-worker`.

Optional controls are `--ocr-dpi 36..600` (default 300), `--minimum-confidence 0..1` (default 0), and `--json`. Progress and JSON output contain stage, page, coverage, hash, minimum/mean block confidence, and provider-limit information, never recognized OCR strings. Cancellation stops the current worker and withholds incomplete output.

The source and font are read as bounded local files and staged with exclusive creation in a private per-user temporary workspace. The destination must be a new `.pdf` path in an existing directory. Existing files are never replaced. Before publication, the workflow reopens the output with PDFium and checks its structure, extracted source/OCR text, page geometry, and rendered page hashes; it then verifies that the exact attested bytes were persisted.

The worker pipeline has strict file, page, render, text, block, coordinate, and time limits. Unsupported encryption/signatures, nonzero page rotation or other unsupported page geometry, unrepresentable font glyphs, text boxes that cannot fit, and provider/version mismatches fail closed. PoDoFo does not independently prove visual preservation; the separate PDFium comparison supplies that evidence. `provider_limitations` in `--json` reports the selected writer's limitations.
