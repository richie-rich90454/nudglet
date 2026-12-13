# OpenAPI Contract Diff

The desktop workspace compares two explicitly selected local OpenAPI 3.x documents in JSON or YAML form. Each file is limited to 1 MiB. The operation reads files only, does not contact an API server, and does not fetch or dereference external `$ref` values. Windows UNC paths and mapped network drives, reparse points, directories, and POSIX symbolic links are rejected. A POSIX network-mounted filesystem may not be distinguishable from local storage.

The review lists changes by severity and kind. It supports filtering the paged results to breaking, non-breaking, or informational findings. Each result shows a sanitized JSON Pointer-like location and a short impact description. The core intentionally omits schema values and credential contents from change messages.

## Classifications

The shared structural comparator can report removed and added HTTP operations, parameter contract changes, breaking request/response schema changes, response-type changes, newly required request fields, effective authentication requirement or referenced security-scheme changes, operations newly marked deprecated, and OpenAPI specification-version changes. Added operations are classified non-breaking; removed operations and contract-narrowing changes are classified breaking; newly deprecated operations and specification-version changes are informational.

These are the comparator's explicit compatibility rules, not a complete proof of compatibility. The parser compares supported structural parts of OpenAPI 3.x and does not execute servers, evaluate runtime behavior, fetch external references, or resolve every possible schema composition. Unsupported structures or ambiguous schema semantics can make a classification incomplete or conservative. This tool does not validate that the documents are suitable for a particular API gateway, client generator, or provider.

## Limits and privacy

The core parser limits each input to 1 MiB, structural depth to 128, nodes to 100,000, findings to 10,000, and serialized result accounting to 8 MiB. A depth, node, or input limit can reject the comparison. If the finding or result limit is reached, the report marks its change list truncated; the displayed coverage is then partial. The severity counters count changes retained under the result limits.

API descriptions can contain internal route names and security configuration. The workspace displays selected filenames, OpenAPI `info.version`, endpoint locations, and parser messages. It does not copy schema values, descriptions, or credential values into findings. The source documents are not retained in the workspace after comparison, and the report can be cleared at any time. Raw document buffers and read chunks are cleared after parsing/comparison. No output document is generated.
