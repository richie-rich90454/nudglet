# JSON Schema Inference & Validator

JSON Schema Workbench infers a reviewable JSON Schema Draft 2020-12 candidate from local JSON samples and validates a JSON instance against a supplied schema. Both workflows use the shared C++ core. Input files are read as bounded UTF-8 text and are never changed.

## Infer a candidate schema

Each inference input is one complete JSON document. Required properties are those present in every observed object at that location. Nested object and array item shapes are merged across samples. Inference preserves observed type differences, including `null`, and produces deterministic schema JSON.

The CLI accepts one or more inline samples, files, or a single standard-input sample. For example:

```text
nudglet data schema-infer --sample-file examples/json-schema-sample-1.json --sample-file examples/json-schema-sample-2.json --json
```

The JSON output contains the candidate under `schema`, plus the sample count and warnings. To write only the schema, omit `--json`; the schema is written to standard output and cautions are written to standard error. The sample files are not modified.

Useful options:

- `--max-enum-values N` retains a string enum only when its distinct observed values fit in the selected limit (0 through 64; the default is 8).
- `--no-enums` disables string-enum inference.
- `--no-numeric-bounds` disables observed numeric minimum and maximum constraints.
- `--no-string-patterns` disables recognized string-pattern inference.

The desktop page accepts multiple selected sample files or pasted documents separated by a line containing only `---`. It displays the generated schema and inference cautions. **Copy schema** places the current candidate on the clipboard; edits to sample text or options invalidate the previous candidate.

## Validate an instance

Provide one instance and a schema file:

```text
nudglet data schema-validate --file examples/json-schema-valid-instance.json --schema-file examples/json-schema-validation-schema.json --json
```

`valid` is `true` only if all evaluated assertions pass and the report is not truncated. Each issue contains an RFC 6901 instance JSON Pointer, the schema JSON Pointer identifying the keyword, the keyword name, and a value-free explanation. Exit status is 0 for a valid instance, 1 for an invalid or truncated validation report, and 2 for invalid input, an invalid schema, or an operation error.

The desktop page can load local instance and schema files or accept pasted text. It lists all bounded issues with instance and schema pointers. It does not include instance values in validation explanations.

## Supported validation subset

The validator supports boolean schemas; `type`, `enum`, `const`; object `properties`, `required`, `additionalProperties`, `minProperties`, and `maxProperties`; array `items`, `minItems`, `maxItems`, `uniqueItems`, `contains`, `minContains`, and `maxContains`; numeric `minimum`, `maximum`, `exclusiveMinimum`, `exclusiveMaximum`, and `multipleOf`; string `minLength`, `maxLength`, and `pattern`; and `allOf`, `anyOf`, `oneOf`, and `not`. `$ref` accepts local JSON Pointers only. Schema annotation keywords such as `title`, `description`, `default`, `examples`, and `format` are accepted; `format` is annotation-only and is not validated.

External references and unsupported assertion keywords are rejected instead of silently ignored. This is a bounded Draft 2020-12 subset, not a claim of full JSON Schema conformance. Pattern expressions use the ICU regular-expression engine with per-pattern time and stack limits; behavior is not guaranteed to match every ECMAScript regular-expression edge case.

## Limits and inference cautions

- Each JSON document is limited to 1 MiB. Inference accepts at most 1,000 samples and 4 MiB combined sample text; generated schema output is limited to 8 MiB.
- Parsed inputs and evaluation are bounded to 100,000 nodes and depth 256. Validation stores at most 1,000 issues.
- Validation accepts at most 256 distinct patterns, each no larger than 4 KiB, and evaluates at most 2,000 instance/pattern pairs.
- Numeric minimum and maximum constraints describe observed extrema and may reject future valid data.
- String enums and recognized patterns describe observed values and may overfit. Pattern inference is intentionally limited to UUID, ISO-like date, digit-only, uppercase-word, and lowercase-word forms. An enum takes precedence over a pattern at the same schema node.
- String lengths are validated when specified by a schema, but are not inferred. Empty observed arrays produce an unconstrained `items` schema. Fields that appear in only some observed objects remain optional. Additional properties remain allowed unless the supplied schema says otherwise.

The CLI and desktop workflows use the same local core implementation. The validator checks data shape and schema assertions; it does not contact a schema registry, resolve external files, or make network requests.
