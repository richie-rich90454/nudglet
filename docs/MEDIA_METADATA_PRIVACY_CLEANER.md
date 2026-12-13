# Media Metadata Privacy Cleaner

The Media Metadata Privacy Cleaner reads selected JPEG and PNG files locally, lists metadata blocks with fixed redacted labels, and previews category-based removal before writing a new output file. It accepts at most 32 MiB per input and validates JPEG framing or PNG chunk bounds and CRCs. Export uses an exclusive new-file path; an existing file is never replaced.

## Review and removal

The available categories are location, device, recording software, timestamps, embedded comments, and other metadata. EXIF, XMP, IPTC, and some PNG fields are removed as complete blocks because changing individual values safely would require rebuilding internal offsets or chunk structures. A selected block can therefore contain unrelated values. Removing color-profile or resolution metadata can change how some viewers display an image.

PNG `zTXt` and compressed `iTXt` values are validated with zlib in a fixed 16 KiB scratch buffer. Each expanded stream is limited to 4 MiB and all compressed text in one image is limited to 16 MiB expanded. The bytes are discarded immediately; their text values are not displayed, stored in findings, or searched. Malformed compressed data and values over either limit fail the inspection instead of being treated as complete.

## Coverage limits

- The cleaner does not decode pixels, inspect image content, inspect embedded thumbnails or other payloads, or validate image-codec correctness.
- Unknown ancillary PNG metadata is treated as removable metadata. Unknown critical chunks are retained because removing them could damage the image; the report marks that coverage gap.
- It supports JPEG and PNG only. WebP, TIFF, GIF, HEIF/AVIF, MP4, and other formats are unsupported.
- Diagnostics show block types, offsets, sizes, and category possibilities, never metadata values.

See also [Image Metadata Privacy Auditor](IMAGE_METADATA_PRIVACY_AUDITOR.md) for the separate read-only metadata audit workflow.
