# Binary & Hex Inspector

Binary & Hex Inspector shows bounded hexadecimal and printable-ASCII rows, absolute byte offsets, known signatures, selected common header fields, and byte differences between two files. It does not decode or render arbitrary binary payloads.

## Region preview and save

The desktop workflow requires an ordinary local source file no larger than 64 MiB. Enter a zero-based byte offset and a length from 0 through 16 MiB. **Preview extraction** reads that range and displays at most the first 1 MiB in the paged hex/ASCII view. The preview summary identifies the requested offset and byte count. A matching preview is required before **Save region…** becomes available; changing the source, offset, or length clears that review state. Saving rereads the selected source and compares the entire selected range with the reviewed bytes, so a source change after preview requires a fresh preview.

Saving asks for an explicit destination path, creates a new file exclusively, and refuses to replace an existing file or the selected source. The selected bytes are written as-is, flushed, and read back through the exclusive handle for exact byte-for-byte verification. Cancellation and write or verification errors remove an incomplete file when the platform permits it. The desktop input read limit remains 64 MiB, and saved output is limited to 16 MiB. The file's contents are not printed in the operation summary.

The CLI supports the same bounded extraction as:

```text
nudglet project binary extract --file INPUT --offset OFFSET --length LENGTH --output NEW_FILE [--json]
```

All four selection and output options are required. CLI extraction verifies the temporary output bytes before publishing it as a new destination, and never replaces an existing path. JSON output reports `exact_byte_readback_verified: true` only after that verification succeeds. The CLI input limit is 64 MiB; the extracted range limit is 16 MiB. The output contains the exact binary slice and is intentionally not included in JSON or console output.

## Limits and interpretation

The displayed hex view is capped at 1 MiB and 64 bytes per row. Comparisons are capped at 16 MiB per selected range and 10,000 listed differences. Signature recognition and header interpretation are bounded heuristics: a match does not validate the full file format, integrity, authenticity, or safety. Unknown bytes remain available as raw bytes for explicitly selected extraction.

## Focused coverage sources

- `tests/binary_hex_inspector_test.cpp` covers core inspection, comparison, extraction, bounds, and cancellation.
- `tests/binary_hex_inspector_cli_test.cmake` covers command-line views, source preservation, exact exported bytes, readback reporting, overwrite refusal, and invalid ranges.
- `tests/binary_hex_inspector_workspace_test.cpp` covers exclusive verified file output, source preservation, overwrite refusal, cancellation, size limits, and the explicit desktop save action.
