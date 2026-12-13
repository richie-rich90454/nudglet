# Encoding & Line Ending Doctor

Encoding & Line Ending Doctor inspects text bytes, identifies likely encodings and newline styles, and creates review-only conversion previews. It does not overwrite the opened source file.

## Desktop

Paste UTF-8 text into the source field or choose **Open raw local file…**. File loading preserves exact bytes, including UTF-16/32 NUL bytes and malformed sequences. While a raw file is selected, the source field is a read-only marker; choose **Switch to pasted text** to leave raw-file mode and enter UTF-8 text.

Choose a source encoding or leave **Automatic (UTF-8 preferred)** selected. Automatic detection honors recognized BOMs, then looks for a repeated zero-byte layout characteristic of ordinary BOM-less UTF-16/32 text before accepting valid UTF-8. Other non-UTF-8 input is passed to ICU legacy-encoding detection. The zero-byte heuristic examines at most the first 512 bytes, requires at least three readable code units, and is intended for ASCII-range text; select the encoding explicitly for short samples, binary-looking data, or non-ASCII-heavy UTF-16/32. The confidence threshold defaults to 80. A low-confidence guess does not produce a conversion preview. If you know the source encoding, select it explicitly.

The source choices are UTF-8, UTF-16 little-endian, UTF-16 big-endian, UTF-32 little-endian, UTF-32 big-endian, Windows-1250 (Central European), Windows-1251 (Cyrillic), Windows-1252 (Western), ISO-8859-1, ISO-8859-2, Shift_JIS, GB18030, and Big5. UTF-8, UTF-16, and UTF-32 byte-order marks are recognized and removed from the UTF-8 preview unless **Preserve recognized BOM** is selected; preservation emits the UTF-8 BOM matching the converted preview.

Select **Replace invalid sequences with U+FFFD** only when you want a preview that substitutes malformed bytes. It is off by default. **Preserve recognized BOM** keeps a matching UTF-8, UTF-16, or UTF-32 mark as a UTF-8 BOM in the converted result. The line-ending option can preserve input endings or normalize them to LF, CRLF, or CR. The report includes counts for CRLF, LF, and CR and identifies mixed styles.

When common Western or Cyrillic mojibake markers are found, the tool may offer a separate repair candidate using Windows-1252 or Windows-1251 round trips. This is a narrow heuristic: it may not identify other encoding mistakes, and matching text can be coincidental. Compare it with the ordinary UTF-8 preview before using it.

The UTF-8 preview and mojibake candidate remain separate from the source. **Copy** places the exact candidate bytes on the clipboard. **Use … as input** puts a candidate into the in-memory text field for another diagnosis; it does not modify or save the original file. ASCII control bytes other than line feeds and tabs are shown as `\xNN` in the preview display for readability; copying retains the original preview bytes.

Each operation accepts at most 1 MiB of source bytes. If invalid bytes or an unsupported encoding prevent conversion, the report shows the relevant byte offset and findings without inventing a preview. The report includes a short hexadecimal source excerpt, encoding candidates and confidence, BOM status, newline counts, and bounded findings.

## Command line

Diagnose a local file, normalize newline endings in a preview, and print structured JSON:

```sh
nudglet data encoding-doctor --file ./notes.txt --line-endings lf --json
```

Select a known legacy encoding explicitly:

```sh
nudglet data encoding-doctor --file ./old-notes.txt --source-encoding windows-1252
```

For malformed bytes, the default behavior reports the error and withholds the UTF-8 preview. To explicitly preview replacement characters, use:

```sh
nudglet data encoding-doctor --file ./damaged.txt --source-encoding utf-8 --replace-invalid-sequences --json
```

The command also accepts positional text or `--stdin`. Available source encodings are `auto`, `utf-8`, `utf-16le`, `utf-16be`, `utf-32le`, `utf-32be`, `windows-1250`, `windows-1251`, `windows-1252`, `iso-8859-1`, `iso-8859-2`, `shift-jis`, `gb18030`, and `big5`. Available newline targets are `preserve`, `lf`, `crlf`, and `cr`. `--minimum-confidence` sets the automatic legacy-detection threshold from 0 to 100; `--preserve-bom` retains a matching recognized mark in the converted UTF-8 output; `--no-mojibake-repair` suppresses the optional repair candidate.

The CLI writes previews to standard output or includes them in JSON; it never edits the input file. JSON includes encoding and detection metadata, newline counts, findings, encoding candidates, and preview fields. Invalid source bytes are represented losslessly through a base64 companion field when the raw source is not valid UTF-8. Exit code 0 indicates no warning/error finding, 1 indicates findings that need review, and 2 indicates invalid command input or an operation error.

## Limits

Encoding detection is heuristic. Some single-byte legacy text is also valid UTF-8, so automatic mode prefers UTF-8 in that case. A user-supplied encoding choice is more reliable when known. The mojibake repair only handles a narrow common case; it cannot infer the intended original text in general. Document formats such as DOCX or PDF are outside this tool's scope.
