# Nudglet

**Small fixes. One shortcut away.**

Nudglet is a local-first native desktop utility suite written in C++20. Its full product specification and 100-capability catalog are in [FULL_PLAN.md](FULL_PLAN.md).

## Current development state

The current build produces a command-line application and shared C++ core. File diagnostics and local text tools are available:

- `file identify` checks a file header against common format signatures and reports extension mismatches.
- `files portability-check` scans a directory against Windows, macOS, Linux, or FAT32 filename and size rules.
- `text unicode-detect` reports invisible, unusual, nonbreaking, bidi-control, and confusable Unicode characters and checks NFC and NFKC normalization.
- `text cleanup` normalizes whitespace and line endings, removes copied formatting artifacts and adjacent duplicate lines, fixes common Markdown list spacing, and joins wrapped prose.
- `text email-clean` previews a cleaned copy of an email conversation, preserving the input file while removing recognized quoted history, signatures, forwarding headers, duplicate legal footers, and mailing-list boilerplate.
- `text rewrite` analyzes sentence length, repeated wording, and English readability, then offers a deterministic rewrite preview for safe concision edits.
- `text terminology-audit` checks a document against a user-defined glossary and finds terminology conflicts, capitalization differences, and undefined abbreviations.
- `text compare`, `text merge-preview`, and `text merge-three-way` compare revisions at word, sentence, or paragraph granularity, preview selected changes, and report conflicting edits.
- `text citation-audit` checks numeric and author-year citation correspondence, reference duplicates and fields, and DOI structure offline; explicit flags enable optional DOI resolution and URL accessibility checks.
- `text markdown-repair` lints Markdown and returns a conservative repaired preview for common fence, table, front-matter, heading, list-indentation, escaping, and whitespace issues.
- `docs audit-links` checks Markdown projects for missing local links and images, path capitalization, missing anchors, duplicate references, and unused image assets.
- `capabilities list` shows all 100 catalog entries with their current implementation states.

The desktop shell and remaining capabilities are not implemented yet. See [IMPLEMENTATION_STATUS.md](IMPLEMENTATION_STATUS.md) for verified progress. The current tools report their detection limits and do not modify input files.

## Build

Requirements: CMake 3.28 or newer, Ninja 1.11 or newer, Git, and a C++20 compiler. The vcpkg bootstrap is repository-local and does not modify the global toolchain.

On Windows, run:

```powershell
.\scripts\bootstrap-vcpkg.ps1
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

On macOS or Linux, run:

```sh
./scripts/bootstrap-vcpkg.sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

Use the `release` preset for optimized builds. The manifest and registry baseline are pinned in `vcpkg.json` and `vcpkg-configuration.json`.

## Command-line usage

```text
nudglet file identify ./submission.pdf --json
nudglet files portability-check ./submission --target windows --json
nudglet files portability-check ./submission --target fat32 --max-file-size 4294967295
nudglet text unicode-detect "pаypal" --json
nudglet text unicode-detect --file ./notes.txt --json
cat ./notes.txt | nudglet text unicode-detect --stdin --json
nudglet text cleanup --file ./notes.txt --json
cat ./notes.txt | nudglet text cleanup --stdin
nudglet text email-clean --file ./copied-email.txt --json
nudglet text scrub-secrets --file ./notes.txt --pattern EMP-42-SECRET --json
cat ./notes.txt | nudglet text scrub-secrets --stdin --json
nudglet data csv-repair --file ./contacts.csv --json
nudglet data csv-repair --file ./european.csv --delimiter semicolon --no-header --json
nudglet text rewrite --file ./draft.txt --json
cat ./draft.txt | nudglet text rewrite --stdin --text-only
nudglet text terminology-audit --file ./draft.txt --glossary ./terminology.json --json
nudglet text compare --base-file ./before.txt --revision-file ./after.txt --granularity sentence --json
nudglet text merge-preview --base-file ./before.txt --revision-file ./after.txt --accept-change 2 --json
nudglet text merge-three-way --base-file ./base.txt --local-file ./local.txt --incoming-file ./incoming.txt --json
nudglet text citation-audit --file ./paper.txt --json
nudglet text citation-audit --file ./paper.txt --resolve-dois --confirm-network --json
nudglet text citation-audit --file ./paper.txt --check-urls --confirm-network --json
nudglet text markdown-repair --file ./README.md --json
cat ./README.md | nudglet text markdown-repair --stdin --text-only
nudglet text markdown-repair --file ./README.md --lint-only --json
nudglet docs audit-links ./docs --json
nudglet capabilities list --search unicode --json
```

`file identify` exits with status 2 when the file is empty, unknown, truncated, or its extension conflicts with a recognized signature. `files portability-check` exits with status 1 when it finds an error-level incompatibility. Both commands preserve the input tree.

`text unicode-detect` accepts a UTF-8 argument, `--file PATH`, or `--stdin`, and exits with status 1 when it finds suspicious characters or text that is not NFC or NFKC normalized. It rejects invalid UTF-8 and inputs over 1 MiB. Confusable findings are candidates for review, not claims of malicious intent.

`text cleanup` accepts the same input sources, rejects invalid UTF-8, limits input to 1 MiB and 100,000 lines, and writes cleaned text to standard output without changing the source. Its JSON output includes the cleaned text and byte/change counts. By default it straightens typographic quotes, removes soft hyphens and zero-width copy artifacts, collapses repeated spaces and blank lines, removes adjacent duplicate lines, normalizes Markdown list spacing, and joins wrapped prose. Fenced and indented code lines are preserved. Use `--quotes preserve`, `--keep-copy-artifacts`, `--keep-duplicate-lines`, or `--no-join-wrapped-lines` to retain those parts of the input.

`text email-clean` accepts copied UTF-8 email text as an argument, `--file`, or `--stdin`; it validates UTF-8 and is limited to 1 MiB and 100,000 lines. It previews the newest message with recognized quoted reply tails removed, strips standard forwarded-message header blocks while keeping the forwarded body, and trims RFC-style or common mobile signatures, mailing-list subscription footers, and repeated confidentiality/rights footer lines. The JSON report includes each removal category and its original one-based line range. Use the `--keep-quoted-history`, `--keep-signatures`, `--keep-forwarding-headers`, `--keep-duplicate-footers`, and `--keep-mailing-list-boilerplate` flags to preserve those categories. Recognition is deliberately heuristic: ambiguous text remains in the preview, and no input file is overwritten.

`text scrub-secrets` accepts UTF-8 text as an argument, `--file`, or `--stdin`, validates UTF-8, and limits input to 1 MiB. For sensitive material, prefer `--file` or `--stdin` because text and custom `--pattern` argument values may be retained in shell history or visible to local process inspection. It previews likely labeled API keys, access tokens, credentials, common provider token signatures, PEM private-key blocks, password-like values, ASCII email addresses, common formatted phone numbers, and exact custom identifiers added with repeatable `--pattern` options (1–256 UTF-8 bytes each, at most 32 patterns and 4 KiB total). Findings are merged into deterministic byte ranges; JSON includes only range offsets, categories, and the redacted preview, never matched values. This is heuristic text-only assistance: it does not parse or modify DOCX, PDF, or other native document formats, and missed or incorrectly classified values remain possible. Review the preview before using it; the source is never overwritten.

`data csv-repair` accepts UTF-8 delimited text as an argument, `--file`, or `--stdin`, with a 1 MiB input limit. It detects comma, semicolon, tab, or pipe delimiters from the first logical record, or accepts `--delimiter` to select one explicitly. It reports quote errors, delimiter and field-count differences, duplicate or empty header names, UTF-8 BOMs, unsupported wide-encoding BOMs, invalid UTF-8, NUL bytes, and embedded newlines in quoted fields. JSON includes logical row and physical line ranges with exact row previews. Only unambiguous missing trailing empty fields are shown as candidate rows, and candidates are never applied. Broken quotes, missing values, encoding conversion, and ambiguous repairs are left for review; the source is never overwritten. Use `--no-header`, `--keep-bom`, or `--hide-embedded-newlines` to adjust the review.

`text rewrite` accepts the same input sources, rejects invalid UTF-8, and limits input to 1 MiB, 200,000 words, and 100,000 sentences. It reports repeated words and sentences, long sentences, sentence-length variation, and deterministic concision suggestions. The report returns at most 10,000 findings and marks the report when that limit is reached. The rewritten preview applies only unambiguous repeated-article removals and safe phrase substitutions; grammar-sensitive and overlapping suggestions remain available for review. It never changes the source. English Flesch scores use an approximate syllable heuristic and are computed only for text containing ASCII letters without non-ASCII letters, so they may be misleading for non-English writing. Use `--json` for structured output or `--text-only` for just the preview. This build performs local deterministic analysis and does not provide AI rewriting.

`text terminology-audit` checks a UTF-8 text argument, `--file`, or `--stdin` against a required JSON glossary file. The glossary may contain `terms` entries with a `preferred` term, optional `variants`, and optional `enforce_capitalization` flag; `abbreviations` entries with an uppercase `abbreviation` and its `definition`; and `known_abbreviations` to allow project-specific abbreviations. Inline definitions such as `Application Programming Interface (API)` are recognized, including common plural forms such as `APIs`. The audit reports inconsistent or conflicting term forms, capitalization differences, and the first undefined use of an abbreviation. Unknown glossary fields and duplicate JSON object keys are rejected to catch configuration mistakes. It reads at most 1 MiB of document text and glossary JSON, validates UTF-8 and glossary ambiguity, limits glossary JSON nesting to 64 levels, supports at most 256 glossary term forms, and returns at most 10,000 findings. It never changes the source. The command exits with status 1 when it finds issues and status 2 for invalid inputs or glossary files.

Example `terminology.json`:

```json
{
  "terms": [
    { "preferred": "email", "variants": ["e-mail"] },
    { "preferred": "GitHub", "variants": ["Git Hub"] }
  ],
  "abbreviations": [
    { "abbreviation": "API", "definition": "Application Programming Interface" }
  ],
  "known_abbreviations": ["HTTP", "JSON"]
}
```

`capabilities list` is a lightweight catalog; entries marked `not_started` describe planned capabilities and are not available for processing. Implementation state is separate from metadata completeness: empty formats or platform lists on entries with incomplete metadata mean those details have not yet been declared or verified.

`text compare` reports changes at word, sentence, or paragraph granularity and groups nearby edits. Sentence boundaries use ICU's Unicode sentence rules with common English title abbreviations and initials. `text merge-preview` accepts selected change IDs and/or group IDs and leaves unselected text as it was in the original revision. `text merge-three-way` combines non-overlapping edits from local and incoming revisions; overlapping edits report each side's full text over the conflict span and remain unchanged in the preview for manual resolution. Core comparisons accept a cancellation token. Each revision is limited to 1 MiB and 100,000 tokens. To keep work bounded, comparisons are limited to a 2,048-edit distance and 20 million diff steps. Merge conflict checks are limited to 20 million pairs, 10,000 conflicts, and 8 MiB of aggregate conflict text. The compare command exits with status 1 when revisions differ, the three-way merge exits with status 1 when conflicts remain, and invalid or excessive inputs use status 2.

`text citation-audit` accepts UTF-8 text as an argument, `--file`, or `--stdin`; it recognizes common References, Bibliography, and Works Cited headings, numbered bracket citations, parenthetical author-year citations, numbered reference entries, DOI identifiers, and common DOI resolver URLs. It reports unmatched citations, uncited entries, exact duplicate entries or repeated numbered references, malformed DOI identifiers, likely missing author/year/title details, and mixed citation styles. The analysis is heuristic and reports byte offsets for review; it does not rewrite or invent references. Inputs are limited to 1 MiB, 100,000 lines, and 20,000 detected reference entries, and reports contain at most 10,000 findings. The command stays offline unless `--resolve-dois` or `--check-urls` is used with `--confirm-network`. DOI resolution contacts `doi.org` and may follow a checked redirect to a publisher. URL checks request the extracted HTTP(S) URLs directly. Before sending requests, the CLI prints what will be sent and to whom. It does not send the full document text; remote hosts may log the selected identifiers, URLs, and normal HTTP request metadata. Only standard HTTP/HTTPS ports are accepted; credential-bearing URLs, local host names, and nonpublic IP destinations are blocked. Redirects are checked individually, limited to five, and each target has a 15-second timeout plus response header and body limits. At most 20 targets are checked per operation, with each target limited to 8 KiB and all target strings together limited to 64 KiB. Remote checks exit with status 1 for unsuccessful, blocked, or invalid targets; local audit findings also use status 1 and invalid or excessive inputs use status 2. For DOI syntax, see the [DOI Handbook](https://www.doi.org/doi-handbook/html/) and [libcurl security guidance](https://curl.se/libcurl/security.html).

`text markdown-repair` reads UTF-8 Markdown from an argument, `--file`, or `--stdin`; it rejects invalid UTF-8 and inputs over 1 MiB or 100,000 lines. The repaired preview is capped at 4 MiB; if safe repairs would exceed that cap, the command reports an input/resource error instead of building an oversized result. It previews missing closing fences and front-matter delimiters, missing ATX heading spaces, malformed table separators and short rows, tabs before list markers, trailing whitespace, and runs of more than two blank lines. It also reports skipped heading levels, duplicate or malformed top-level front-matter lines, rows with excess table cells, and suspicious backslash escapes. Fenced code blocks, including blockquoted fences, and indented code blocks remain unchanged. Repairs preserve source line endings and table content; ambiguous heading hierarchy, duplicate metadata values, excess cells, and escapes are reported without guessing. Markdown parsing is intentionally conservative and front-matter validation is a heuristic, not a full YAML parse. Findings are limited to 10,000. Use `--lint-only` to suppress preview edits, `--text-only` to print only the preview, or `--json` for the preview and line-based findings. The command exits with status 1 when findings are present and status 2 for invalid or excessive input. The source file is never overwritten.

`docs audit-links [directory]` scans a local documentation project without network access or source changes. It checks single-line and multiline Markdown inline and reference links, image references, HTML `a href` and `img src` attributes (including tags split across lines), path capitalization, Markdown heading and HTML anchors, repeated destinations, and unused image assets. Heading anchors use a conservative GitHub-style slug, with duplicate-heading suffixes; explicit `{#id}` attributes and HTML `id` or anchor `name` attributes are recognized. External and protocol-relative URLs are skipped. Fenced and indented code, inline code spans, HTML comments, and top-level YAML or TOML front matter are ignored. Project-root paths and percent-encoded paths are supported. The scan skips generated and vendor directories such as `.git`, `node_modules`, `build`, `dist`, and `vendor`, and it does not follow symbolic links. Directory traversal is limited to 100,000 entries and 20,000 Markdown files; each Markdown file is limited to 1 MiB, total Markdown input to 64 MiB, and retained Markdown lines to 100,000 across the project. Link references and definitions are limited to 200,000 total each, and findings are capped at 10,000. Unreadable, oversized, invalid UTF-8, and line-truncated content appears as a limitation; anchor checks against incomplete content are suppressed, and unused-image analysis is suppressed for incomplete scans. Use `--json` for a structured report. The command exits with status 1 when it finds issues or limitations and status 2 for invalid or excessive input.

## Privacy and file safety

The default operations run locally and do not alter source files. Unicode Detective analyzes supplied text in memory and does not echo the original text in its JSON report. Text Cleanup, Email Thread Cleaner, Secret Scrubber, CSV Repair, and Markdown Repair return transformed text or row candidates only as previews; these commands never write the source. Secret Scrubber findings contain no matched text. Its current implementation handles UTF-8 text only and does not perform native document redaction. Markdown Asset & Link Auditor reads local Markdown and directory entries only; it does not request network URLs or follow symbolic links. Citation DOI resolution and URL accessibility checks require explicit flags and confirmation; they never send the full document. Remote hosts may log the requested identifiers, URLs, and normal HTTP request metadata. Other network-dependent and AI-assisted features are not available in the current build.

## License

Nudglet is licensed under GPL-3.0-only. See [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
