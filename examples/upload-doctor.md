# Upload Doctor

Upload Doctor checks a selected upload profile against facts supplied by a caller. In the desktop workspace, open or edit one bounded JSON manifest and choose **Evaluate profile**. The profile and evidence remain local; the workspace does not open or parse the document bytes.

The ready-to-use example is [`upload-doctor-profile.json`](upload-doctor-profile.json). The same manifest shape is accepted by the CLI:

```text
nudglet upload check --manifest ./upload-doctor-profile.json
```

## Manifest shape

The manifest has `profile` and `facts` objects. Profile constraints are optional and apply only when configured. Available profile fields are:

- `profile_id`
- `allowed_extensions`, `allowed_signatures`, and `allowed_pdf_versions`
- `minimum_file_size_bytes`, `maximum_file_size_bytes`
- `minimum_page_count`, `maximum_page_count`
- `page_dimension_bounds` with minimum and maximum width and height in PDF points
- `encryption_policy`: `unrestricted`, `require_unencrypted`, or `require_encrypted`
- `maximum_unembedded_fonts`, `maximum_unmapped_fonts`
- `minimum_digital_signatures`, `require_all_signatures_valid`
- `maximum_metadata_fields`, `maximum_sensitive_metadata_fields`
- `require_structurally_valid`

Signature names are `pdf`, `jpeg`, `png`, `tiff`, `office_zip`, `plain_text`, and `unknown`. Any unspecified profile constraint is not checked.

The `facts` object may contain these caller-observed fields: `extension`, `signature`, `file_size_bytes`, `page_count`, `page_dimensions`, `pdf_version`, `encrypted`, `unembedded_font_count`, `unmapped_font_count`, `digital_signature_count`, `invalid_digital_signature_count`, `metadata_field_count`, `sensitive_metadata_field_count`, and `structural_validity`.

Every fact is an observation object. For example:

```json
"page_count": {"state": "observed", "value": 5}
```

The state must be `observed`, `partial`, `unavailable`, or `failed`. `observed` and `partial` require a value; `unavailable` and `failed` must not contain one. Page dimensions are an array of `{ "width_points": number, "height_points": number }`. Structural validity is `valid`, `invalid`, or `incomplete`.

The example manifest shows all supported fields. Use evidence from a trusted, format-aware inspection. A missing or partial fact needed by a configured rule makes that check incomplete; it does not count as passing. The report lists each issue, its severity and related fact, the affected page when available, an explanation, and a recommended correction. Readiness means only that the supplied facts satisfy the configured profile; it is not a guarantee that a portal will accept the file.

## Limits and corrections

The desktop manifest is limited to 4 MiB and a 4 KiB path. The combined extension, signature, and PDF-version profile lists allow at most 64 entries. Core limits include 100,000 pages and page-dimension records, 256 findings, 128 MiB of evidence values, and a maximum reported file size of 1 TiB. The desktop operation is cancellable, and it does not write to the selected manifest or document.

This capability has no document parser or portal backend. It does not inspect file signatures, PDF structure, fonts, signatures, encryption, metadata, or page geometry itself; those observations must be supplied by a caller. The CLI accepts profile and fact observations only and does not accept corrected-copy candidates.

The core can validate candidate bytes only when a caller supplies both a correction candidate and an independent format-aware output verifier. This desktop workspace has no correction producer, verifier, or file writer, so it does not offer, select, or save corrected copies. It reports recommendations for a separate, explicitly reviewed workflow instead.
