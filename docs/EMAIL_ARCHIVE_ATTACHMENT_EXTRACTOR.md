# Email Archive Attachment Extractor

The extractor reads selected local EML files and MBOX archives, traverses supported MIME entities, and writes unique attachment payloads into an existing output directory. It does not change source archives. Every payload and the versioned manifest is created as a new file; existing files are never replaced. SHA-256 values are recorded in the manifest, checked against each newly written payload before publication, and checked again by `mail verify-attachments`.

```text
nudglet mail extract-attachments --input mailbox.mbox --output-dir ./attachments --json
nudglet mail verify-attachments --manifest ./attachments/attachments-manifest.json --directory ./attachments --json
```

Normal multipart bodies are walked in MIME order. Attached `multipart/*` entities and `message/rfc822` entities are traversed recursively, including forwarded messages inside attached multipart containers. These container entities are not emitted as opaque files: their leaf payloads are extracted instead. Descendant leaves of an attached multipart container are treated as attachments even if that part omits `Content-Disposition: attachment`; they keep their own safe decoded filename when present, otherwise a generated filename is used. Source references remain anchored to the outer EML/MBOX message and include the depth-first MIME part number.

Traversal is bounded by the configured MIME depth and part-count limits, the 32 MiB decoded nested-container limit, and the 256 MiB aggregate decoded nested-container limit across the extraction batch. The API permits up to 16 MIME levels, 200,000 parts, 128 MiB per nested container, and 1 GiB aggregate nested bytes. Existing input-file, batch-input, header, attachment, record, and manifest bounds also apply. Cancellation is checked during transfer decoding and between MIME entities; an unsuccessful extraction rolls back files created during that operation.

Filenames are decoded from supported RFC 2047/RFC 2231 parameters, reduced to a leaf name, restricted to a conservative ASCII set, and prefixed with an attachment number. Identical payloads share the first output file and are linked by a manifest duplicate reference. Every record retains its source file basename, input order, outer message number, MIME part number, original filename, MIME metadata, byte count, SHA-256, safe output filename, and optional duplicate reference. The manifest is self-checksummed and does not disclose the input's local directory. CLI output omits Message-ID by default; `--include-message-ids` explicitly opts in.

Malformed boundaries or transfer encodings, unsupported transfer encodings, invalid headers, or resource-limit violations fail the extraction rather than publishing a partial manifest. The extractor is not a general-purpose MIME renderer and does not reconstruct an attached multipart container as a single file. Content type declarations are retained as metadata and do not validate a file's actual format. `mail verify-attachments` verifies manifest structure/checksum and file size/SHA-256; it does not determine whether an attachment is safe to open.
