# CSV Locale & Type Normalizer

The CSV Locale & Type Normalizer builds review candidates for explicitly configured columns. It can format decimal and grouping separators, parse dates using an explicit date order, and normalize locale-specific booleans. Unconfigured columns and the header row are preserved. Identifier-like values, including leading-zero and long numeric strings, stay unchanged unless you explicitly enable identifier conversion for that configured number column.

French numeric input accepts narrow nonbreaking spaces, nonbreaking spaces, and ordinary spaces between digit groups; malformed group widths are left unchanged with a finding. Output uses the target locale's configured grouping separator. Boolean tokens are matched without regard to ASCII letter case, including uppercase `SÍ` and `NÃO` in automatic locale mode.

The desktop workspace accepts pasted UTF-8 CSV text or a local CSV/text file up to 1 MiB. It exposes delimiter selection or detection, source and target locales, header handling, date and boolean output formats, and bounded per-column policies. Policies use zero-based column indexes, one per line:

```text
1:number
2:date:dmy
3:boolean
4:number:allow-id
```

Date orders are `auto`, `dmy`, `mdy`, and `ymd`. `allow-id` is accepted only on a number policy. Columns with no policy are left verbatim. Ambiguous or invalid conversions remain unchanged and appear in findings. Row candidates are review-only; malformed rows are preserved. The combined candidate preview starts from the exact input and replaces only rows for which the core produced a suggestion, preserving untouched rows, delimiter, quoting, and line endings.

The workspace supports cancellation and pages through rows and findings. Export creates a new file with exclusive creation, refuses existing destinations, and never modifies the source. Review the full candidate preview and findings before using an exported file. The core bounds input to 1 MiB, logical rows to 100,000, fields per row to 4,096, policies to 4,096, findings to 10,000, and candidate row text to 2 MiB. The desktop combined preview has a 3 MiB cap.

Input must be valid UTF-8. This workspace handles delimited text; it does not open spreadsheet workbooks, infer arbitrary encodings, execute formulas, or alter spreadsheet cell formats or workbook metadata. Locale inference is conservative, and ambiguous values are reported instead of guessed. On POSIX systems, portable filesystem APIs cannot reliably distinguish all network mounts from local mounts.

CLI example:

```sh
nudglet csv normalize --file ./sales.csv --delimiter semicolon \
  --source-locale de-DE --target-locale en-US \
  --column 1:number --column 2:date:dmy --json
```

The CLI outputs the unchanged source plus row and cell suggestions; it does not rewrite the input file.
