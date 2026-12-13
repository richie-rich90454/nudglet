# Text & Document Secret Scrubber

Text Secret Scrubber finds likely API keys, access tokens, credentials, private-key blocks, password-like values, email addresses, formatted telephone numbers, and exact configured identifiers. It returns byte ranges and categories without copying the matched values into findings. Its output is a review-only preview with every detected range replaced by `[REDACTED]`.

The desktop workspace accepts pasted UTF-8 text or a selected local UTF-8 text file up to 1 MiB. Custom identifiers are entered one per line (up to 32 patterns, 256 bytes per identifier, and 4 KiB total). A scan can be canceled. The workspace displays findings by category and byte range, paginates large results, and shows the redacted preview explicitly. Export creates a new file with exclusive creation: it refuses existing destinations and never overwrites the source.

The current implementation operates on UTF-8 text. It does not parse DOCX, ODT, PDF, image, archive, or other binary document containers, and it does not rewrite native document structure. For those formats, extract text through a suitable local parser first, review the extracted text with this tool, and treat its preview as plain text. Detection is heuristic; missed and false-positive values are possible. Inspect the full redacted preview before sharing it. The source remains unchanged.

Sensitive text is processed locally and is not sent to a service. The desktop source editor necessarily displays the text supplied by the user. Findings never reveal matched values; the preview is the only output where source text appears, after detected ranges are masked.

The CLI supports UTF-8 text as an argument, `--file`, or `--stdin`:

```sh
nudglet text scrub-secrets --file ./notes.txt --pattern EMP-42-SECRET --json
```

For sensitive values, prefer `--file` or `--stdin` because command-line arguments may appear in shell history or local process inspection. CLI and desktop processing share the core 1 MiB input, pattern, and finding limits. See the root README for the full CLI reference.
