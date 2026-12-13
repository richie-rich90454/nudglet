# Image Metadata & Privacy Auditor

The Image Metadata & Privacy Auditor inspects supported image containers for metadata that may disclose location, device identifiers, timestamps, editing software, comments, authorship, thumbnails, or other opaque values. Findings contain fixed category labels, byte ranges, and counts; they never contain metadata values.

## Supported containers and bounds

The core accepts complete JPEG, PNG, and WebP byte streams up to 32 MiB and retains at most 8,192 findings. It validates container framing and reports incomplete coverage instead of treating unsupported or malformed metadata as clean. Supported inspection includes EXIF, IPTC, XMP, PNG text metadata, PNG modification time, and WebP EXIF/XMP/ICC chunks. XMP support includes bounded standard JPEG packets, GUID-linked JPEG extended-packet reassembly, and compressed or uncompressed PNG `iTXt` packets. A malformed, incomplete, conflicting, or over-limit XMP packet remains opaque and keeps coverage incomplete.

Extended JPEG XMP is joined only when GUID references, chunk offsets, and declared lengths agree. Exact duplicate chunks are tolerated; gaps, overlaps, conflicting data, oversized groups, or unreferenced groups are not interpreted. PNG compressed XMP is inflated with a strict zlib-method check and a 1 MiB expanded-packet limit. XMP inspection does not resolve DTDs or entities and never fetches external resources.

## Review and cleanup

The native workspace provides paged, redacted findings and a preview of selected removals. Removal operates on complete metadata blocks, so choosing one privacy category can also remove unrelated fields in the same EXIF, IPTC, or XMP block. The preview marks opaque metadata and can remove all supported metadata, including color profiles and unclassified ancillary/application chunks. WebP RIFF sizes and VP8X feature flags are adjusted when metadata chunks are removed. PNG modification time can be set explicitly in UTC.

Export requires a distinct new path. Publication uses exclusive creation, and the desktop workspace reads the finished file back for byte verification; existing files and the source image are never replaced. Source image-payload bytes are preserved by the metadata-removal path, but metadata preservation is not guaranteed for removed blocks.

## Limits

TIFF, GIF, HEIF, and AVIF containers are unsupported. Other compressed text is not decoded. The tool does not decode image pixels, inspect embedded-thumbnail pixels, parse EXIF maker notes, edit metadata values, or correct JPEG timestamps. Unknown or retained metadata may contain private values, and block-level removal can discard useful unselected metadata. POSIX network-mounted filesystems cannot be reliably distinguished from local filesystems. Review the findings and preview before publishing a cleaned copy.

## CLI example

```text
nudglet image metadata-audit photo.jpg --remove-location --output photo-clean.jpg --json
```

The CLI reports the requested transformation and findings in JSON without returning metadata values. Use `--remove-all-supported` to remove all recognized removable metadata, or `--set-png-time YYYY,MM,DD,hh,mm,ss` to update a PNG `tIME` chunk. The output must be a new path.
