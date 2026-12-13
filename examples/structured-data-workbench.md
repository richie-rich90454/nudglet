# Structured Data Workbench

Inspect, validate, canonically format, and compare JSON, YAML, TOML, XML, and INI. The desktop workspace accepts pasted text or local files, reports parser locations, and shows a deterministic preview. The CLI offers the same five formats and optional semantic comparison:

```text
nudglet data workbench json --file ./settings.json
nudglet data workbench yaml --file ./settings.yaml --compare-file ./settings-copy.yaml --json
nudglet data workbench toml --file ./pyproject.toml
nudglet data workbench xml --file ./feed.xml --compare-file ./feed-normalized.xml
nudglet data workbench ini --file ./service.ini --json
```

The `--text` argument and `--stdin` input forms are also supported. A format must be selected explicitly; the workbench does not guess a parser from a filename. The JSON report includes `valid`, canonical output, and an error object with a zero-based UTF-8 byte offset and one-based line and Unicode code-point column. Parser messages avoid echoing document fragments or scalar values.

Input is limited to 1 MiB per document, canonical output to 8 MiB, parsed work to 100,000 nodes, and nesting depth to 256. Cancellation is checked while validating UTF-8, during bounded traversals, and between parser stages. The underlying parser call itself is not preemptible; the small input limit bounds that interval. Invalid UTF-8, NUL bytes, and limit violations are reported as operation errors. Malformed source is reported as a located validation finding.

Comparison ignores JSON object, YAML mapping, TOML table, and INI section/key order. Array and sequence order, YAML document-stream order, and XML child order remain significant. XML attribute order and the choice between CDATA and equivalent escaped text are ignored. XML declarations are ignored for comparison; comments, processing instructions, and document type declarations are retained. XML checking is for well-formedness, not DTD or XML Schema validity, and no external resource is fetched. JSON Schema validation is not part of this workbench.

INI follows a conservative documented profile: case-sensitive names, blank lines, full-line `#` and `;` comments, `[section]` headers, and literal `key=value` values. Duplicate keys are rejected. Values are not interpolated, unescaped, or stripped of inline comments. This is not an emulation of every platform-specific INI dialect.

The original input is never edited. Canonical formatting can normalize whitespace and member order and may omit comments or other source-only syntax; XML comments and processing instructions are retained. Review the complete preview before copying or exporting. These actions are available only when the primary document is valid. Export creates a new file exclusively and refuses to overwrite an existing file or an opened source. The on-screen preview may be shortened; copy and export use the complete bounded canonical output.

The desktop rejects UNC paths and unclassified Windows drives. POSIX does not provide a portable way to identify every network-mounted filesystem, so choose local paths when using the desktop workspace.
