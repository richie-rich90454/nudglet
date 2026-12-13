# Text Cleanup

Text Cleanup prepares a local, editable preview for copied or poorly formatted UTF-8 text. It can normalize line endings and Unicode whitespace, collapse repeated spaces and excess blank lines, convert curly quotes to straight quotes, normalize common copied bullet markers, remove selected zero-width formatting artifacts, join wrapped prose lines, and remove adjacent duplicate non-empty lines. Markdown headings, lists, tables, thematic breaks, indented code, and fenced code receive structural handling so common document boundaries and code spacing are preserved.

The desktop page accepts pasted text or a selected local text file. Each operation is limited to 1 MiB and 100,000 lines and rejects invalid UTF-8. The cleaner builds a separate editable preview; the source editor and source file are not changed by cleanup. You can review or edit the preview, copy it, or explicitly place it into the input editor. Applying the preview changes only the in-memory editor contents. It does not save over the opened file. A canceled operation discards its result after the bounded core operation finishes.

The CLI accepts text as an argument, from a file, or from standard input. It writes the cleaned result to standard output and never modifies the input file:

```sh
nudglet text cleanup --file ./notes.txt
cat ./notes.txt | nudglet text cleanup --stdin --quotes preserve --no-join-wrapped-lines
nudglet text cleanup --file ./notes.txt --keep-copy-artifacts --keep-duplicate-lines --json
```

By default, curly quotes are converted to straight quotes, common copy artifacts and adjacent duplicate lines are removed, and wrapped prose lines are joined. Use `--quotes preserve`, `--keep-copy-artifacts`, `--keep-duplicate-lines`, and `--no-join-wrapped-lines` to retain those source features. JSON mode returns `cleaned_text`, `input_bytes`, `output_bytes`, and the number of reported changes. See [the worked example](../examples/text-cleanup.md).

Text Cleanup is a deterministic formatting aid, not a full Markdown parser or document editor. It recognizes common Markdown structures to avoid destructive joining, but it does not preserve all application-specific layout semantics. Review the preview before using it, especially for prose whose line breaks have meaning. It handles UTF-8 text only; it does not parse or rewrite DOCX, PDF, image, archive, or other binary document formats.
