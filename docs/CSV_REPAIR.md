# CSV Repair

CSV Repair diagnoses bounded UTF-8 delimited text and produces a non-destructive, row-level review. It reports broken quoting, delimiter inconsistencies, incorrect field counts, malformed headers, byte-order marks, invalid UTF-8, suspicious NUL bytes, and valid embedded newlines in quoted fields. It never writes into the source file or guesses missing data.

## Desktop workflow

Open **CSV Repair**, paste delimited text or select **Open CSV…**, then choose the parsing settings and select **Build preview**. Automatic delimiter detection examines only the first logical record and considers comma, semicolon, tab, and pipe. Select **Custom** to set one printable ASCII delimiter. The remaining options control whether the first record is a header, whether a leading UTF-8 BOM is removed from the output preview, and whether valid embedded newlines are reported.

The **Findings and validation** tab shows severity, finding type, logical row, physical line span, byte offset, and the explanation. The **Rows and preview** tab shows each logical row's exact original bytes and any candidate. **Include selected candidate** adds only that row's provided suggestion to the separate output preview; **Use original row** removes that selection. No other row changes are applied. Copy is available for valid UTF-8 output without NUL or unsafe control bytes. **Export as new file…** writes the complete bounded preview to a new local path and refuses to replace existing files or the source.

UTF-8 data can be edited in the source field. Files containing invalid UTF-8, NUL bytes, or unsafe control bytes stay byte-preserved and read-only so the encoding diagnostics and export do not silently change their contents. Use **Clear source** to start fresh. CSV Repair supports UTF-8 only; UTF-16/UTF-32 BOMs are diagnosed and preserved without conversion. On POSIX systems, a portable local-versus-network mount distinction is unavailable, so a selected mount may still be remote.

## CLI workflow

Print a structured report:

```powershell
nudglet data csv-repair --file .\examples\csv-repair-sample.csv --json
```

Specify a delimiter and mark the first row as data:

```powershell
nudglet data csv-repair --stdin --delimiter semicolon --no-header --json
```

The CLI exits with `1` when findings are present, `0` when none are reported, and `2` when source selection or options are invalid.

## Bounds and limits

- Input: 1 MiB per operation.
- Logical rows: 100,000; fields per row: 4,096.
- Findings: 10,000; row candidate output storage: 1 MiB.
- At most 16 missing trailing empty fields are offered as a candidate, and only for a structurally valid UTF-8 row with a known expected field count and no delimiter ambiguity. Missing values are unknown, so the candidate remains opt-in.
- Automatic delimiter selection is a first-record heuristic. Broken quotes that leave row boundaries ambiguous, extra fields, malformed data, and encoding errors are preserved for review instead of being rewritten.
- CSV is a family of dialects; the tool does not implement every vendor-specific escape convention or infer a schema.
