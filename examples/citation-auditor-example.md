# Synthetic Citation Auditor Example

This file contains fictional names and text solely to demonstrate the local report. None of the entries or DOI-like strings below refer to real sources. Do not cite them or run remote DOI checks on them.

The sample claim is discussed in [1, 2].

## References

[1] Sample, A. (2024). Fictional methods for a demonstration. Example Journal. DOI: 10.1234/not-a-real-record.
[3] Example, B. (2022). Another fictional entry. Sample Review.

Run a local report without network access:

```text
nudglet text citation-audit --file examples/citation-auditor-example.md --json
```

The auditor should report that citation [2] has no matching numbered entry and that the numbered entry [3] is not cited. The DOI-like string has a structurally valid shape; that says nothing about registration or metadata correspondence.
