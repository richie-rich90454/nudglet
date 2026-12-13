# JSONL / NDJSON Repair

JSONL Repair checks each physical line as an independent JSON value. It continues after malformed lines so valid records before and after a damaged record remain available for review. It never edits the source.

## Use the CLI

Pass text directly, select a regular file, or provide standard input. Add `--json` for per-record previews, byte ranges, findings, and conservative candidates.

```text
nudglet data jsonl-repair '{"id":1}'
nudglet data jsonl-repair --file ./events.jsonl --json
nudglet data jsonl-repair --stdin --json < ./events.ndjson
```

Exit status is `0` when no findings were retained, `1` when findings or report truncation are present, and `2` when input cannot be read or exceeds a hard bound. Invalid source bytes are represented as base64 in JSON so the report remains valid JSON and the bytes can be recovered exactly.

## Review in the desktop workspace

Open a local file or paste text, then choose **Inspect records**. The paged list shows each physical line's state. Select a line to review its original bytes, finding locations, and any candidate. Candidate selection only includes that line in a separate preview; valid lines are copied byte-for-byte, while invalid, blank, unsupported, and unselected lines are omitted. Review the complete preview before copying it or saving it to a new path. Export uses exclusive file creation and will not overwrite the source or another existing file.

The display escapes control bytes, invalid UTF-8, and invisible direction marks. An opened file is analyzed from its exact bytes until the editor is changed. After an edit, the edited text is treated as a new source input.

## Findings and repair limits

The analyzer reports invalid UTF-8, UTF-8 BOMs, UTF-16/32 BOMs that it cannot parse, invalid JSON, likely truncated values, blank lines that may indicate missing records, extra delimiters, and differences in top-level value types or object key sets. A valid record is not blocked by errors on other lines. Blank-line contents, missing record values, and missing fields are never inferred.

A delimiter candidate is offered only when a bounded set of likely delimiter positions is checked and the resulting candidate parses as strict JSON. If distinct candidate outputs are valid among those positions, the report marks the delimiter finding but withholds an automatic candidate. Every offered candidate remains unapplied until selected by the user.

Hard bounds are 1 MiB per input, 256 KiB per physical line, 100,000 physical records, 256 JSON nesting levels, 20,000 findings, and 10,000 candidate previews / 1 MiB of candidate text. The first valid record provides an advisory comparison of top-level JSON type and object key set; the tool does not infer nested schemas, value types, required fields, or domain-specific validity. Unsupported wide encodings are preserved in the source preview but are not decoded or repaired. On POSIX systems, network mounts cannot be reliably identified by the native workspace; choose a local path.
