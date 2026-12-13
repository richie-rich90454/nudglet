# PDF Form & Annotation Integrity Doctor

The desktop **PDF Form & Annotation Integrity Doctor** provides a bounded, read-only review of one local PDF. It uses the same qpdf-backed inspector as `nudglet pdf audit-forms INPUT.pdf --json` and leaves the input unchanged.

## Review workflow

1. Choose a local PDF and select **Inspect forms**.
2. Review overall coverage, then open **Findings**, **Form fields**, or **Annotations**.
3. Select a row to view its available non-sensitive evidence.

The report identifies AcroForm field structure, duplicate-name groups, required fields without a value, value status, widget counts, missing or malformed appearance references, hidden or non-viewable annotations, local link destination structure, and whitelisted action types. It reports field positions and generated duplicate-name group IDs, but never shows field names, field values, JavaScript bodies, link targets, or other action parameters.

## Bounds and coverage

The workspace accepts one ordinary local PDF up to 32 MiB. The inspector applies hard limits of 10,000 pages, 100,000 visited page/form-tree nodes, 20,000 field records, 50,000 annotations, 10,000 action nodes, depth 64, and 1,000 findings. Traversal results expose whether coverage is complete and whether records or findings were truncated. Unknown or unsupported structures stay unknown; partial coverage is not presented as a clean result. Cancellation is checked during file reading and between qpdf operations. An active qpdf parse call must finish before it can observe cancellation.

This is structural evidence, not a complete PDF conformance check. Appearance integrity is checked structurally: the report flags a missing or empty `/AP /N` normal appearance, a zero-length normal appearance stream, a missing or unusable normal appearance when the associated field has a value, and an appearance stream without usable `/Resources` while a value exists. Field values are never read into the report. The inspector does not render appearances, validate `/AS`-versus-value correspondence, evaluate `/BBox` geometry, resolve inherited resources, or prove that an appearance is fresh; freshness remains explicitly unknown. It does not execute document actions, contact external destinations, or verify external link targets. XFA and unsupported destinations can make coverage incomplete. Link checks are limited to simple local destination structure.

The matching command-line operation is:

```text
nudglet pdf audit-forms INPUT.pdf --json
```

The CLI emits schema version 1 JSON and returns a nonzero incomplete-result status when parsing or bounded traversal is incomplete or records/findings are truncated. Neither the command nor the desktop page modifies the source PDF.
