# Image Format Compatibility Doctor

The CLI command `nudglet image compatibility FILE` and the desktop workspace inspect a selected local image without changing it. The input is read once as an ordinary non-symlink file, with a 64 MiB maximum. The CLI and desktop paths use their existing no-follow and file-identity checks before passing the bounded bytes to the inspector.

## First-frame pixel decoding

When requested, the doctor asks the linked FFmpeg software decoder to validate one frame for JPEG, PNG, WebP, TIFF, GIF, HEIF/HEIC, and AVIF. SVG is never evaluated. HEIF/AVIF decoding is enabled only after the doctor's own bounded ISO-BMFF brand parser identifies those bytes as a HEIF/AVIF image. The in-memory FFmpeg reader cannot open a separate path or network protocol.

HEIF/AVIF availability is reported from the installed FFmpeg ISO-BMFF reader's matching still-image extension and at least one relevant registered video decoder. AVIF uses the AV1 decoder; HEIF checks HEVC, AV1, VP9, and H.264. These registry facts only indicate that the build has a potential decode path. The doctor still attempts to decode the selected input and reports `first_frame_decoded`, `unavailable`, or `failed` based on that attempt. A missing demuxer extension or codec is reported as unavailable. A malformed or unsupported payload is not described as decoded.

The FFmpeg path caps compressed input at 64 MiB, probes at most 8 MiB, limits image dimensions to 16,384 pixels per side and 16 million pixels total, and uses at most two decoder threads. The compatibility check validates dimensions without retaining converted pixel buffers. It reports whether decoded dimensions match the metadata parser's dimensions. Only the first decoded frame is checked; later animation frames, HEIF/AVIF auxiliary images or tiles, and later TIFF pages are outside this check.

## Metadata scope and limits

The header and metadata scan is limited to 100,000 structures. SVG declarations are scanned up to 1 MiB without parsing XML or resolving entities. HEIF/AVIF property inspection is limited to the primary item's supported spatial extent, pixel-information, color-profile, and associated auxiliary-type properties. Unsupported essential properties, ambiguous associations, nonuniform channel depths, and unsupported auxiliary types remain incomplete or unknown.

Pixel decoding does not verify complete format conformance, preserve embedded profile metadata, predict export results, or promise that a conversion will work. The doctor does not encode an output image. A runtime codec inventory is not a substitute for decoding the selected payload.
