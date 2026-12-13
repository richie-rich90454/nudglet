# Upload Doctor

Upload Doctor compares a submission profile with bounded local-file observations or caller-supplied facts and reports missing, failed, partial, and out-of-policy checks. The report is a readiness aid; it does not claim that an unobserved property passed.

## Desktop workflow

Open a profile manifest in the Upload Doctor workspace, select a local file for bounded inspection, review the resulting fact states, then run the cancellable evaluation. You can leave the file unselected to evaluate caller-supplied manifest facts as before. The workspace presents readiness, evidence coverage, issues, explanations, recommendations, and any verified extension-copy choices. Values that contain control or bidirectional characters are displayed with visible escapes.

## Manifest workflow

For caller-supplied facts, the CLI accepts a UTF-8 JSON manifest containing `profile` and `facts` objects:

```text
nudglet upload check --manifest ./examples/upload-doctor-profile.json --json
```

Each fact uses one of four states: `observed`, `partial`, `unavailable`, or `failed`. Observed and partial facts include a typed `value`; unavailable and failed facts do not. The profile defines file, page, dimension, PDF-version, encryption, font, signature, metadata, and structural rules. The included [example profile](../examples/upload-doctor-profile.json) shows the full shape.

## Local byte inspection

The core exposes `inspect_upload_file` for a caller that has already selected a local file and supplied its bounded bytes and extension. The default limit is 32 MiB; oversized spans are rejected instead of inspected as if complete. It reports the exact size of the supplied span and conservative signatures for PDF, JPEG, PNG, TIFF, ZIP, and valid UTF-8 text. PDF facts come from the existing qpdf preflight and font auditor. A `valid` structural result means qpdf parsed without recovery warnings and the page tree, Info dictionary, and signature-field traversal completed; it is not a claim of full PDF conformance. Page, font, metadata, and signature facts are marked partial when traversal or evidence is incomplete.

The CLI can inspect a selected file directly with a profile-only manifest:

```text
nudglet upload check --manifest ./examples/upload-doctor-local-inspection-profile.json --file ./document.pdf --json
```

`--file` reads at most 32 MiB and uses the selected file's extension. In this mode the manifest must omit `facts`; it cannot override observations made from the file. File bytes are held only for the bounded inspection and are cleared after use. Cancellation is checked between parser stages, though an active qpdf parse cannot be interrupted.

Signature findings describe signed PDF fields and ByteRange structure; they do not validate cryptographic signatures, certificates, trust, or revocation. The invalid-signature count is always partial and counts structurally malformed ByteRanges, so an observed zero does not imply cryptographic validity. Font mapping evidence reports whether a ToUnicode stream is present, not whether its contents are correct or glyph coverage is complete; the unmapped-font count is therefore always partial. Metadata counts and sensitive-field counts use PDF Info property names only; XMP presence makes those counts partial. The inspector never examines metadata values to infer sensitivity or returns those values. ZIP magic uses the legacy `office_zip` fact category, but the inspector does not unpack or validate Office/ODF package contents. Image headers are recognized without claiming image integrity or dimensions.

The desktop reads an explicitly selected local file in cancellable chunks, rejects files over 32 MiB, and passes the complete read-only byte span to `inspect_upload_file` before evaluating the selected profile. Cancellation stops file reading between chunks and is checked between parser stages; an active qpdf parse cannot be interrupted. When a file is selected, its inspected facts replace any `facts` object in the manifest; a profile-only manifest is accepted. Without a selected file, the caller-facts workflow remains available. The CLI caller-facts and direct-file paths remain available.

## Verified extension-only copy

For an explicitly selected local file, Upload Doctor can propose a new byte-for-byte copy when its detected signature is permitted by the profile and the current extension is missing, disallowed, or conflicts with the detected signature. The core considers only profile-allowed extension/signature pairs it recognizes: PDF/`.pdf`, JPEG/`.jpg` or `.jpeg`, PNG/`.png`, TIFF/`.tif` or `.tiff`, ZIP/known Office and ODF extensions, and recognized UTF-8 text/`.txt`, `.csv`, `.md`, or `.log`. Unknown signatures and unsupported pairs do not produce a proposal.

Each proposed option is independently inspected using the exact selected byte span and the proposed extension. Upload Doctor offers it only when the verifier reports the exact byte count and SHA-256 and the observations establish complete compliance with every configured profile check. If several allowed extensions match the detected signature, all independently compliant choices are listed and the workspace calls out the ambiguity; it does not rank or choose one. If the choice set exceeds the bounded proposal limit, no partial list is offered.

Choose **Save selected verified copy…** only after reviewing a proposal. The picker requires the proposal's extension. Saving creates a new file using exclusive creation, writes the same bytes, and verifies exact read-back. It refuses to replace an existing file and refuses the selected source path. The source is never renamed or altered. The bounded source bytes are held in memory only while a verified choice is available, then cleared after a successful save, when results are cleared, or when the workspace closes. Caller-facts-only manifests remain read-only and cannot produce copy proposals.

This is an extension-only correction; it does not convert content. ZIP signatures are not unpacked or validated, so Office/ODF extensions may remain ambiguous even when the profile accepts them. Cryptographic signature validity, package-internal format identity, image integrity, and unconfigured portal rules are not established.

## Limits

The extension-only copy is the only implemented correction action. The workspace does not reduce file size, convert PDF versions, remove encryption or metadata, embed fonts, add font mappings, adjust page dimensions, add or repair signatures, or repair document structure. It does not invoke portal parsers. A ready result is only as complete and accurate as the observations supplied by the caller or produced by the bounded local inspector.
