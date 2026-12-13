# JSONL / NDJSON Repair

The desktop workspace lets you edit or open one bounded JSON Lines document, inspect every physical line independently, review findings, select any conservative one-delimiter candidate, and build a separate repaired preview. Valid records are included exactly as they appeared in the source. Invalid, blank, unsupported-encoding, or otherwise unselected records are never synthesized; omitted records are counted in the preview status. The source is not changed.

The CLI supports both regular files and standard input:

```text
nudglet data jsonl-repair --file ./events.jsonl
nudglet data jsonl-repair --stdin --json < ./events.ndjson
```

For example, paste this into the desktop editor:

```jsonl
{"id":1,"ok":true}
{"id":2,"ok":false,}
{"id":3,"ok":true}
```

Inspect the records, select the suggested candidate on line 2, and build the repaired preview. The preview keeps lines 1 and 3 byte-for-byte and removes the one extra comma from line 2. Copy or save only after reviewing that separate preview.

Input is limited to 1 MiB, each physical line to 256 KiB, and the document to 100,000 records. Reports are capped at 20,000 findings and 10,000 conservative candidates / 1 MiB of candidate text. JSON nesting is capped at 256 levels. A candidate is offered only when removing one delimiter produces strict JSON; if distinct candidates parse successfully, the analyzer withholds the suggestion as ambiguous. Review and select every offered candidate explicitly. No missing field values or record contents are inferred. The first valid record provides only an advisory top-level type and object-key-set comparison, not a full schema.

The source editor and repaired preview display invalid bytes, controls, and invisible direction marks as escapes. Until the source editor is changed, inspection uses the exact opened bytes; editing the escaped view creates a new text input. Copy and save are available only after building a preview, and both use the exact assembled output bytes rather than its escaped display. Saving creates a new file exclusively and never overwrites an existing file or the opened source. On POSIX, mounted network filesystems cannot be reliably identified, so choose local paths.

See the [JSONL / NDJSON Repair guide](../docs/JSONL_REPAIR.md) for command usage, findings, and coverage limits.
