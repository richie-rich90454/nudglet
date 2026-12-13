# Submission Package Validator

The Submission Package Validator checks an explicitly selected local directory against a UTF-8 JSON checklist. It reports required and unexpected files, filename spelling and case collisions, size limits, file signatures and declared MIME types, plus requested PDF structure rules. Scanning is read-only; symbolic-link entries are rejected rather than followed.

## Checklist

Each file requirement has a project-relative `path`. Optional fields are:

| Field | Meaning |
| --- | --- |
| `max_size_bytes` | Maximum allowed file size. |
| `extensions` | Accepted filename extensions, including the leading period. |
| `format` | Expected local file-signature format name. |
| `mime` | Declared MIME type to compare with the detected signature. |
| `require_unencrypted` | Require a PDF with no encryption dictionary. |
| `page_size_points` | Require every inspected PDF page's MediaBox dimensions, in points. Width and height may be swapped to allow landscape/portrait orientation. |
| `page_size_tolerance_points` | Absolute tolerance for either dimension; defaults to 1 point. |
| `minimum_signatures` | Minimum structurally identified PDF signature fields or DocMDP signature dictionaries. |
| `required_attachments` | Required embedded-file names, compared without ASCII case differences. Names ending in `.pdf` also require a bounded nested-PDF content check. |

Example checklist:

```json
{
  "report_unlisted_files": true,
  "files": [
    {
      "path": "Abstract.pdf",
      "max_size_bytes": 5242880,
      "extensions": [".pdf"],
      "format": "PDF document",
      "mime": "application/pdf",
      "require_unencrypted": true,
      "page_size_points": {"width": 612, "height": 792},
      "page_size_tolerance_points": 1,
      "minimum_signatures": 1,
      "required_attachments": ["appendix.pdf"]
    }
  ]
}
```

Run the local CLI validator with:

```text
nudglet submission validate --package ./submission --requirements ./requirements.json --json
```

For encrypted PDFs that need page, signature-count, or attachment evidence, optionally add `--password-file ./pdf-password.txt`. The file must be a regular, non-symbolic-link local file no larger than 4 KiB. Password text is never accepted as a command-line argument, written to logs, or included in reports. The native workspace offers the same optional file picker and hides the selected file name and contents.

The native workspace accepts this same checklist schema and shows paged findings. Both entry points use the built-in qpdf inspector whenever a required file requests document checks. Applications embedding the core may still provide a custom inspector callback for another document format or controlled fixtures; to satisfy a required `.pdf` attachment, a custom inspector must return bounded attachment-content facts as well as the attachment name.

## PDF evidence and limits

The built-in inspector reads a selected regular file without following a symbolic link and passes bounded in-memory bytes to qpdf. It does not change the PDF. It inspects at most 256 MiB per PDF, one million qpdf objects, 100,000 traversal nodes, the checklist's page and attachment limits, and the configured attachment-name byte limit. qpdf recovery is disabled. A parse warning, malformed structure, unsupported password state, or exceeded inspection bound leaves the affected facts unavailable, which prevents a readiness result from treating a requested check as satisfied.

Encryption status means that qpdf observed an encryption dictionary. An encrypted PDF that can be opened with an empty user password is still reported as encrypted. When qpdf requires a non-empty password and the checklist requests decrypted page, signature-count, or attachment facts, the built-in inspector lazily asks the optional password provider. The CLI reads `--password-file`; the desktop uses its password-file picker. Input is bounded to 4 KiB, opened as a regular non-symbolic-link file, and trailing line endings are removed. The password is held only for the qpdf retry and wiped by the caller and backend after use. If no password is supplied, the file cannot be read, or the password is wrong, encryption remains known, a `password_required` finding is emitted, and the requested decrypted facts stay unavailable. The supplied password applies to the required outer PDF; embedded PDFs must still be independently valid and unencrypted. Supplying a password does not make an encrypted PDF satisfy `require_unencrypted`.

Page sizes come from each page's MediaBox and UserUnit. The check accepts a width/height swap and does not validate visible crop, print, or trim bounds.

Signature evidence counts signature values referenced by signature fields and the catalog's DocMDP entry. It establishes structural presence only; the validator does not verify the signature ByteRange, signed bytes, digest, certificate chain, trust, revocation, or timestamp. A required-signature pass must not be interpreted as a cryptographically valid signature.

Attachment evidence reads names from the PDF EmbeddedFiles name tree and catalog Associated Files array and requires each listed file specification to reference an embedded stream. For attachments whose filename ends in `.pdf` (case-insensitive), the inspector decodes the stream in memory and checks the nested PDF header, qpdf parse result, and bounded page tree. A required PDF attachment must have available content evidence, a valid nonempty page tree, and no encryption. Non-PDF attachment contents are not decoded or validated.

Decoded PDF attachments are capped at 32 MiB each and 128 MiB total per inspected document. Nested PDFs use the checklist page limit, the one-million-object cap, and the 100,000-node/depth traversal caps; oversized or unsupported streams produce an unavailable-content finding. The validator does not extract attachments to disk, retain their bytes in the report, inspect their visual page content, or verify signatures inside them. The outer PDF's signature evidence remains structural only.

An active qpdf parse cannot be interrupted by the current in-process qpdf API. CLI Ctrl+C and desktop cancellation are passed through the core stop token; cancellation is checked during file and password-file reading, before password retry, and between qpdf operations, then honored after an active parse returns. Force-stopping a parse would require moving the qpdf backend into a separately managed worker process.
