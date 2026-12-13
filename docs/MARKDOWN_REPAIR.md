# Markdown Repair & Linter

Markdown Repair inspects bounded UTF-8 text and builds a separate preview. The source is never overwritten. Repairs are shown before export, and lint-only mode reports findings without changing the preview.

## Supported checks

- Adds a matching closer for an unclosed fenced code block, preserving the fence marker, length, and blockquote prefix.
- Normalizes malformed pipe-table separator rows and pads short rows with empty cells when the header and separator make the table boundary clear. Rows with extra cells are reported and preserved.
- Reviews front matter for a missing closing delimiter, malformed top-level key/value lines, and duplicate top-level keys. A missing closer is added only when an unclosed block contains a recognizable top-level key/value pair. This is a heuristic, not a YAML parser.
- Inserts a missing space after an ATX heading marker. Skipped heading levels are reported without changing the hierarchy.
- Expands tabs before list markers using four-column tab stops.
- Reports odd unpaired backslashes before non-punctuation characters as possible accidental escapes. Escaping findings are informational because removing a backslash could change literal text.
- Normalizes trailing whitespace while preserving two-space hard breaks, and removes blank lines beyond the configured maximum of two consecutive blank lines.

Fenced code blocks, blockquoted fences, indented code examples, front matter, and matched inline code spans are protected from ordinary whitespace cleanup. Ambiguous or semantic changes remain for human review.

## Desktop workflow

Open **Markdown Repair**, paste UTF-8 Markdown or select **Open local Markdown…**, then choose **Build repair preview**. Enable **Lint only (no edits)** to inspect without applying safe preview changes. Review the bounded findings and preview, then choose **Export preview as new file…** to save a separate file. The original file is not replaced. Inputs are limited to 1 MiB and 100,000 lines; the full preview is limited to 4 MiB.

## CLI

Build a JSON report and repaired preview:

```powershell
nudglet text markdown-repair --file .\examples\markdown-repair.md --json
```

Lint without applying preview edits:

```powershell
nudglet text markdown-repair --stdin --lint-only --json
```

Print only the repaired preview:

```powershell
Get-Content -Raw .\examples\markdown-repair.md | nudglet text markdown-repair --stdin --text-only
```

The command accepts one source from a text argument, `--file`, or `--stdin`. It rejects invalid UTF-8 and inputs beyond the byte or line limits. Exit status is `1` when findings are present and `2` for invalid or excessive input.

## Limits

Markdown dialects differ. Front matter validation is intentionally shallow, table structure is repaired only when a separator row identifies the table, and heading hierarchy, duplicate metadata values, excess table cells, and possible escaping mistakes are not guessed. Repairs preserve source line endings. Findings are capped at 10,000.
