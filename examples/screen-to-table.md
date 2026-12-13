# Screen-to-Table Extractor

Screen-to-Table reads an explicitly selected local screenshot. Choose the table crop in image pixels, review the detected row and column boundaries, correct every cell that needs attention, set or clear the header row, and export the reviewed matrix. The detector prefers strong ruling lines and falls back to whitespace bands. Possible merged cells are review hints, not definitive merge claims.

Without OCR, the tool returns the detected cells as blank editable values. To use local OCR, build the optional `nudglet-worker-ocr` target with Tesseract installed, keep the language models in a local tessdata directory, then select exact installed language IDs:

```sh
nudglet screen table screenshot.png \
  --region 120 80 960 520 \
  --tessdata /path/to/tessdata \
  --language eng \
  --language chi_sim \
  --format csv \
  --output reviewed-table.csv \
  --json-summary
```

On Windows, quote paths containing spaces and use the corresponding absolute Windows paths. `--ocr-worker` can select an explicit worker executable; otherwise the installed sibling worker is used. `--tessdata` and at least one `--language` must be supplied together. The worker checks that every selected model is installed in the selected directory. Nudglet never downloads the worker, language data, or any other OCR resource.

Only a tightly packed copy of the current cell crop is placed in a randomized private per-user temporary workspace for the isolated OCR worker. Crop dimensions, pixels, and bytes are bounded before the artifact is created, and it is removed after recognition; the private workspace also performs best-effort cleanup when the session ends. The screenshot itself is not changed or sent to a service.

Use `--set-cell ROW,COLUMN=TEXT` as many times as needed and `--header-row ROW` to apply explicit edits before export. `--format` accepts `json`, `csv`, or `tsv`; `--output` must name a new file. Existing outputs are never replaced. `--json-summary` includes recognized and edited cell text, so retain or share it only when intended.

The native workspace provides screenshot selection, crop selection, local language discovery and configuration, cancellable local analysis, cell and header editing, export preview, and no-overwrite save. Screenshot capture is not automatic.
