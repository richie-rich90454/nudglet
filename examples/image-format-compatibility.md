# Image Format Compatibility Doctor

Inspect a local image without writing a converted copy:

```text
Nudglet image compatibility photo.webp
Nudglet image compatibility photo.webp --json
```

The inspector reads at most 64 MiB from an ordinary non-symlink file. It reports container dimensions and supported header facts about sample depth, embedded color profiles, and transparency. JPEG, PNG, WebP, TIFF, GIF, and SVG metadata are inspected within parser limits. HEIF/HEIC and AVIF are identified from their file-type brands; their item properties remain unknown unless a format-specific engine is integrated.

The command queries FFmpeg's runtime codec registry for decoder and encoder availability and advertised pixel depths. That inventory does not promise that Nudglet can convert the selected file. `payload_decoded` is always false: compressed image data, frame contents, and pixel-level transparency are not verified. The current raster path does not carry embedded color profiles through decoding or encoding. SVG is not rendered, external resources are not loaded, and DTD/entity declarations are never expanded or resolved.

Exit status is `0` for a recognized complete scan without compatibility warnings, `1` for unknown formats, limited scans, or compatibility warnings, and `2` when the selected input cannot be read or has malformed supported structure.
