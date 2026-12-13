# AI Provenance Inspector

The AI Provenance Inspector reads image-container metadata and reports the claims it finds. It does not decide whether an image is AI-generated or human-created. Metadata can be removed, edited, forged, or copied from another file, so a tool name or generation field is not proof of authorship.

The desktop workspace is read-only. It inspects a user-selected local file, does not decode image pixels, does not change the file, and makes no network-service calls. It has no configured C2PA verifier. A recognized C2PA-like block is therefore a candidate metadata block, not a verified credential.

## Supported input and metadata

The scanner recognizes JPEG, PNG, WebP, TIFF, and SVG containers. It interprets only the metadata structures listed below; other metadata may be present without appearing in the report.

| Container | Metadata interpreted or identified |
| --- | --- |
| JPEG | Standard XMP packets in APP1 segments; Adobe Extended XMP fragments grouped by GUID, reassembled within bounds, checked against the GUID's MD5 identifier, then interpreted by the same XMP property parser; candidate C2PA/JUMBF sequence blocks in APP11 segments. Other JPEG metadata, including EXIF and IPTC, is not parsed. |
| PNG | `caBX` C2PA-like chunks; `iTXt`, `tEXt`, and `zTXt` text fields; uncompressed XMP in `iTXt` when the keyword is `XML:com.adobe.xmp`; `eXIf` chunks are identified as unsupported metadata. PNG chunk CRCs are checked. Compressed `iTXt`/`zTXt` values are not decompressed. |
| WebP | RIFF `XMP ` chunks; `C2PA` chunks as candidate blocks; `EXIF` chunks are identified as unsupported metadata. |
| TIFF | Classic TIFF and BigTIFF, in either byte order. Tag 305 (`Software`) and tag 700 (XMP) are read. Other TIFF tags are not interpreted. C2PA credentials and authenticity signatures are unsupported. |
| SVG | XML/XMP-like metadata in an SVG document whose `<svg` root appears within the first 4 KiB. C2PA credentials and authenticity signatures are unsupported. |

For recognized text/XMP properties, the inspector uses a bounded name-based classifier. It reports digital source types named `DigitalSourceType`; generation/software claims named `CreatorTool`, `ProcessingSoftware`, `Software`, `Application`, `AppName`, `Generator`, `claim_generator`, or `claimGenerator`; editing information named `History`, `action`, `softwareAgent`, `changed`, or `when`; tool identifiers named `Tool`, `AgentName`, `GeneratorIdentifier`, `AppVersion`, or `SoftwareVersion`; and provenance references named `provenance`, `manifest`, or `credential`. Matching is ASCII case-insensitive. The report preserves bounded property names and source byte locations; a property split across Extended XMP fragments reports separate source spans rather than a false continuous range. It does not interpret the full semantics of XMP histories or C2PA assertions.

JPEG APP11, PNG `caBX`, and WebP `C2PA` handling identifies candidate block locations only. The core does not parse a complete C2PA manifest. JPEG APP11 spans remain separate; they are not cryptographically checked or authenticated by this workspace.

## Status meanings

- **Verified** means a configured external verifier reported success after validating the manifest structure, signature, signer trust, and binding to image content. The desktop workspace and current CLI command do not configure such a verifier, so they cannot report a C2PA credential as verified.
- **Unverified** means a metadata claim or candidate block was found, but it has not been authenticated. A value such as a generator name remains a claim even when its text is readable.
- **Missing** means the relevant information was not found within a complete scan of the supported structures. It says nothing about image origin.
- **Unsupported** means the format or metadata structure is outside the parser's supported scope, verification was unavailable, or the scan could not establish complete coverage.

A malformed container can fail with an error rather than produce a complete report. Reaching a structural limit makes coverage incomplete and can change an otherwise absent field to `unsupported`. TIFF and SVG C2PA status is always `unsupported` in this build.

## Bounds and parser limits

The core accepts non-empty input up to 64 MiB. It caps container structures at 8,192 blocks/markers/chunks/entries, findings at 4,096, and each retained metadata value at 512 bytes. Each Extended XMP packet is limited to the configured input bound and its APP1 fragments count toward the JPEG marker limit. Incomplete, overlapping, malformed, inconsistent-length, out-of-range, oversized, or GUID-mismatched fragment sets are reported as unsupported and are not parsed. A complete packet is allocated and reassembled only after its ranges are proven to cover the packet exactly. TIFF directory traversal is capped at 64 directories; XML nesting is bounded. The desktop page shows at most 32 findings per page, limits the path field to 16 KiB, and bounds the report summary to 64 KiB. These are limits, not guarantees that every metadata convention in an accepted file is recognized.

The XML reader uses a bounded ASCII-name subset. It does not resolve DTDs, custom entities, or external resources; a DTD or malformed/unrecognized XML can leave the scan incomplete. PNG compressed text is not expanded. The Extended XMP GUID's MD5 digest checks packet integrity against that identifier only; it is not a signature, identity check, or authenticity proof. EXIF contents are not interpreted by this provenance scanner. Pixels are never decoded, so no pixel-to-claim binding can be checked here.

## Privacy behavior

Metadata values may contain names, software versions, identifiers, or other personal information. The desktop findings list redacts values by default. The **Show metadata values** checkbox explicitly reveals them on the page; the report is cleared when the selected input changes, and **Clear report** removes the current findings. Values remain present in the core report in memory, so other consumers must redact them before display or sharing unless the user opts in.

The CLI defaults to omitting values from human-readable output and JSON. `--include-values` opts in to printing them; treat that output as potentially identifying. Both front ends read the selected file locally and do not send it to a service. The desktop rejects UNC paths and mapped network drives on Windows. On POSIX, a network-mounted filesystem may not be distinguishable from a local one.

## CLI

Inspect a file without including metadata values:

```text
nudglet image provenance photo.jpg
```

Request structured JSON, still omitting values:

```text
nudglet image provenance photo.jpg --json
```

Include bounded values only when the report will be kept and shared appropriately:

```text
nudglet image provenance photo.jpg --json --include-values
```

The CLI uses the same parser and limits and does not configure a C2PA verifier. Its exit status may be nonzero when findings are unsupported, unverified, or incomplete; read the report fields and limitations rather than treating an exit code as an origin classification.

Each JSON finding includes `byte_spans`, an array of exact source ranges. For ordinary contiguous metadata, the array contains one range and matches `byte_offset`/`byte_count`. If an Extended XMP property crosses APP1 fragments, the array contains multiple ranges and the legacy offset/count fields are zero because no single continuous source range exists.

## Verification gaps

This feature does not provide a C2PA implementation, certificate-chain or signer-trust store, signature verification, manifest validation, revocation checking, or image-content binding verification. It also does not classify pixels or infer image origin from metadata. The desktop and CLI currently have no verifier injection path. A future verifier must be independently implemented and configured to satisfy the core callback contract before any result can be described as cryptographically verified.
