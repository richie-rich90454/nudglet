# Regex Workbench

Regex Workbench provides local, bounded matching and replacement previews for UTF-8 text. It uses RE2's non-backtracking matching engine, so matching cannot trigger catastrophic backtracking.

## Desktop workflow

Open **Regex Workbench** in the desktop workspace tabs. Paste or type source text and an RE2-compatible pattern, then choose **Run matches**. The report includes match count, UTF-8 byte ranges, capture groups, and any performance or result-limit warnings. Enable **Use replacement** to preview rewritten text. Replacement output never changes the source text or writes a file.

The **Escape literal** action quotes literal UTF-8 input as an RE2 pattern. Copy the escaped expression from the pattern field as needed.

## Limits and syntax

- Source text: 1 MiB.
- Pattern: 4 KiB.
- Replacement: 64 KiB.
- Capture groups: 64.
- Stored matches: 10,000; reports identify a lower-bound count when more matches exist.
- Replacement preview: 8 MiB.
- Escaping input: 64 KiB, with the escaped result limited to 128 KiB and the 4 KiB pattern field limit.

RE2 does not support lookaround assertions or backreferences in patterns. Replacement expressions support RE2 capture substitutions such as `\1` through `\9`. Invalid pattern or replacement syntax is reported in the preview; no backtracking regex engine is used as a fallback. Large pattern and input combinations may display a work estimate warning.

The CLI offers the same core operation:

```text
nudglet data regex-workbench '([A-Za-z]+)=(\d+)' --file ./values.txt --replacement '\2:\1' --json
nudglet data regex-escape 'literal text (with punctuation)'
```

All processing is local. Input files are read only, and reports may contain matched or captured source text when requested. Review the preview before copying it elsewhere.
