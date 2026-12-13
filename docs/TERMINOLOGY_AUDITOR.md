# Terminology Consistency Auditor

Terminology Auditor checks UTF-8 text against a glossary you provide. It reports inconsistent term forms, preferred-term capitalization, conflicting forms used for one glossary entry, and likely undefined abbreviations. It never changes the source text.

## Glossary format

Use a JSON object with any of these optional arrays:

- `terms`: objects with a required `preferred` string, an optional `variants` array of strings, and an optional `enforce_capitalization` boolean (defaults to `true`). Each variant is an alternative spelling or name that should be reported in favor of the preferred term.
- `abbreviations`: objects with an uppercase `abbreviation` and its `definition`.
- `known_abbreviations`: uppercase abbreviations that are accepted without a definition in this glossary.

See [`terminology-glossary.json`](../examples/terminology-glossary.json) for a complete example. Terms and variants are matched case-insensitively with Unicode-aware case folding and word boundaries. Capitalization is reported separately when the preferred spelling is otherwise used. The auditor reports a conflicting-term finding when the document contains more than one listed form for the same entry.

Glossary fields are strict: unknown fields, duplicate JSON keys, duplicate forms, invalid UTF-8, excessive nesting, oversized inputs, and invalid abbreviation declarations are rejected. The core operation accepts up to 1 MiB of document text and a bounded glossary; each term form or abbreviation definition is limited to 128 bytes. Technical names containing punctuation, such as `C#` and `C++`, can be listed as glossary forms. A report is capped at 10,000 findings and states when the cap is reached.

## Desktop use

Open the **Terminology Consistency Auditor** workspace, paste or open a local text/Markdown file, and paste or open a JSON glossary. Choose **Audit locally**. Select a finding to see the matched spelling, preferred term, byte offset, explanation, and a bounded source excerpt. Editing either input invalidates the previous report, so the displayed findings always correspond to the current text and glossary. The source remains unchanged.

The workspace accepts plain UTF-8 text and Markdown. Findings carry only the matched form, the preferred glossary form, a byte offset, and a short explanation; the desktop detail view shows a bounded excerpt only after you select a finding. The CLI JSON also includes matched and preferred forms, but does not include full-document excerpts. The source remains local and is never modified or uploaded by this tool. It does not extract text from PDF, Word, or scanned documents. Convert or copy the text locally before auditing those formats.

## CLI use

Audit a file and print structured JSON:

```powershell
nudglet text terminology-audit --file .\draft.md --glossary .\examples\terminology-glossary.json --json
```

Or pass the text directly:

```powershell
nudglet text terminology-audit "Use e-mail and API here." --glossary .\examples\terminology-glossary.json
```

The CLI returns exit code `1` when findings exist, `0` when the audit is clean, and `2` when input or glossary validation fails.

## Detection limits

Abbreviation detection is a deterministic heuristic for uppercase ASCII identifiers from 2 through 12 letters or digits. Common uppercase words are excluded, and a nearby parenthetical expansion can count as an inline definition. Capitalization-only differences use Unicode case handling, including case mappings whose uppercase form expands to a different number of characters. Acronyms, proper names, and product-specific spelling variants should be added to the glossary or `known_abbreviations`; the auditor does not infer a semantic ontology or spell-check arbitrary words. Findings are suggestions for human review.
